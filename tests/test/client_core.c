/* Tests for the client app-core (ARCH-74): the model's reducers, the store,
 * resolution, and the facade over a stepped connection -- the client's own
 * connection loop run on the test's thread, with no socket, no TLS and no
 * thread (oca_client_seam_start_stepped). The test plays the daemon: it feeds the
 * frames a daemon would send, steps the client, and reads back the frames it
 * wrote, so the whole core -- connection loop, queues, reducers and facade --
 * is driven frame by frame, with no UI and no daemon. */

#include "ocs/clock.h"
#include "oca/emailprefs.h"
#include "oca/templates.h"
#include "oca/transcript.h"
#include "oca/wdiff.h"
#include "oca/client.h"     /* the core facade under test */
#include "oca/directory.h"  /* the directory's filters */
#include "testsignin.h" /* the sign-in page's markers, read off what a browser tab is told */
#include "oca/model.h"
#include "oct/blocks.h"
#include "ocw/scopes.h"
#include "oca/emoticon.h"
#include "oca/focus.h"
#include "oca/smartpunct.h"
#include "oct/richtext.h"     /* time tokens: oct_rt_time_token, oct_rt_clock */
#include "oca/store.h"       /* to assert the persisted token/pin */
#include "oca/resolve.h"     /* workspace resolution (REQ-010/011) */
#include "oca/lookup.h"      /* finding a workspace without holding up the app */
#include "oca/wellknown.h"   /* the optional `.well-known` half of REQ-010 */
#include "oca/releasenotes.h" /* What's new: the release notes for a build */
#include "oca/complete.h"    /* who the New message pane may address (REQ-229) */
#include "ocw/protocol.h"
#include "ocw/framebuf.h"    /* the stepped client's frames, split as a daemon splits them */
#include "ocn/tls.h"
#include "ocv/audio_dev.h"
#include "ocvo/dictate.h"
#include "occ/engine.h"
#include "ocd/preview.h"         /* an image's size, read from its header (ARCH-137) */
#include "preview_samples.h" /* images made in memory to upload */
#include "ocx/hpke.h"
#include "ocp/osnotify.h"
#include "ocp/feedback.h"
#include "check.h"
#include "testenv.h"     /* a directory of the suite's own */
#include "oca/signin.h"
#include <mbedtls/sha256.h>
#include "oca/net.h"          /* oca_net_probe, and the stepped connection */
#include "oca/pdm.h"          /* an encrypted DM's sessions, ticked directly */

#include <ctype.h>
#include <math.h>
#include <sqlite3.h>     /* to hand-build a pre-rename store for the upgrade test */
#include "ocs/port.h"      /* ocs_utc_offset_min: the value the core sends on connect */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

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

/* The daemon's voices for read-aloud (ARCH-111), as its TTS_INFO names them. */
static const char *core_tts_voice_label(int v) { return v == 0 ? "Core Low" : "Core High"; }
#define CORE_TTS_VERSION "core-stub-1"
#define CORE_TTS_PREVIEW "This is a test voice."

/* Voice input's recognizer (ARCH-112), as its STT_INFO names it. */
#define CORE_STT_VERSION "core-stt-1"
#define CORE_STT_LANG    "en-US"

/* What the stub's "spoken <marker> at erik" becomes: the spoken mention made a
 * mention. One buffer per marker, so two may be compared at once. */
static const char *spoken_words(int marker) {
    static char buf[10][32];
    snprintf(buf[marker % 10], sizeof buf[0], "spoken %d @%s", marker, "erik");
    return buf[marker % 10];
}

/* Dictation sends what it heard to the client, as the graphical client does. */
static void dict_send(void *ctx, uint8_t mode, uint64_t channel_id, uint64_t thread_root,
                      const int16_t *pcm, size_t samples) {
    (void)oca_client_stt_send((oca_client *)ctx, mode, channel_id, thread_root, pcm, samples);
}

static void stt_say(oca_client *c, uint8_t mode, uint64_t channel, int16_t code, int16_t marker) {
    int16_t pcm[8000];
    memset(pcm, 0, sizeof pcm);
    pcm[0] = code;
    pcm[1] = marker;
    CHECK(oca_client_stt_send(c, mode, channel, 0, pcm, 8000) != 0);
}

static int channel_has_body(const oca_model *m, uint64_t cid, const char *body) {
    for (size_t i = 0; i < m->n_channels; i++) {
        if (m->channels[i].channel_id != cid) continue;
        for (size_t j = 0; j < m->channels[i].n_msgs; j++)
            if (m->channels[i].msgs[j].body && strcmp(m->channels[i].msgs[j].body, body) == 0)
                return 1;
    }
    return 0;
}

/* The id of the message in `cid` whose body is `body`; 0 if there is none. */
static uint64_t body_id(const oca_model *m, uint64_t cid, const char *body) {
    for (size_t i = 0; i < m->n_channels; i++) {
        if (m->channels[i].channel_id != cid) continue;
        for (size_t j = 0; j < m->channels[i].n_msgs; j++)
            if (m->channels[i].msgs[j].body && strcmp(m->channels[i].msgs[j].body, body) == 0)
                return m->channels[i].msgs[j].message_id;
    }
    return 0;
}

static int channel_unread(const oca_model *m, uint64_t cid) {
    for (size_t i = 0; i < m->n_channels; i++)
        if (m->channels[i].channel_id == cid) return m->channels[i].unread;
    return -1;
}

/* The aggregate count for `emoji` on message `mid` (-1 if the message/emoji is
 * absent), and separately whether we reacted (`mine`). */
static int reaction_count(const oca_model *m, uint64_t cid, uint64_t mid, const char *emoji, int *mine) {
    if (mine) *mine = 0;
    for (size_t i = 0; i < m->n_channels; i++) {
        if (m->channels[i].channel_id != cid) continue;
        for (size_t j = 0; j < m->channels[i].n_msgs; j++) {
            const oca_msg *msg = &m->channels[i].msgs[j];
            if (msg->message_id != mid) continue;
            for (uint8_t k = 0; k < msg->n_reactions; k++)
                if (strcmp(msg->reactions[k].emoji, emoji) == 0) {
                    if (mine) *mine = msg->reactions[k].mine;
                    return (int)msg->reactions[k].count;
                }
            return 0;
        }
    }
    return -1;
}

/* A roster member's role / disabled flag (-1 if the user isn't in the roster). */
static int member_role(const oca_model *m, uint64_t uid) {
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == uid) return (int)m->users[i].role;
    return -1;
}
static int member_disabled(const oca_model *m, uint64_t uid) {
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == uid) return (int)m->users[i].disabled;
    return -1;
}

/* The id of a DM channel whose peer is `peer`, or 0. */
static uint64_t dm_with_peer(const oca_model *m, uint64_t peer) {
    for (size_t i = 0; i < m->n_channels; i++)
        if (m->channels[i].kind == OCW_CHANNEL_KIND_DM && m->channels[i].peer_id == peer)
            return m->channels[i].channel_id;
    return 0;
}

/* The id of a channel with the given name, or 0. */
static uint64_t channel_named(const oca_model *m, const char *name) {
    for (size_t i = 0; i < m->n_channels; i++)
        if (m->channels[i].name && strcmp(m->channels[i].name, name) == 0)
            return m->channels[i].channel_id;
    return 0;
}

/* Find a message by id; return NULL if absent. */
static const oca_msg *find_msg(const oca_model *m, uint64_t cid, uint64_t mid) {
    for (size_t i = 0; i < m->n_channels; i++) {
        if (m->channels[i].channel_id != cid) continue;
        for (size_t j = 0; j < m->channels[i].n_msgs; j++)
            if (m->channels[i].msgs[j].message_id == mid) return &m->channels[i].msgs[j];
    }
    return NULL;
}

/* Does channel `cid` hold a message whose body and author display name match? */
static int channel_has_named(const oca_model *m, uint64_t cid, const char *body, const char *name) {
    for (size_t i = 0; i < m->n_channels; i++) {
        if (m->channels[i].channel_id != cid) continue;
        for (size_t j = 0; j < m->channels[i].n_msgs; j++) {
            const oca_msg *msg = &m->channels[i].msgs[j];
            if (msg->body && strcmp(msg->body, body) == 0 && strcmp(msg->author_name, name) == 0)
                return 1;
        }
    }
    return 0;
}

/* The id of the first attachment on any message in channel `cid` (0 if none),
 * filling `fn_out`/`size_out` with its filename + byte size. */
/* The newest video message in channel `cid` (REQ-165), or NULL. */
static const oca_msg *channel_video(const oca_model *m, uint64_t cid) {
    const oca_msg *found = NULL;
    for (size_t i = 0; i < m->n_channels; i++) {
        if (m->channels[i].channel_id != cid) continue;
        for (size_t j = 0; j < m->channels[i].n_msgs; j++) {
            const oca_msg *msg = &m->channels[i].msgs[j];
            if (msg->n_attach && msg->attach[0].media_kind == OCW_MEDIA_VIDEO_MESSAGE) found = msg;
        }
    }
    return found;
}

/* Take fetched bytes for `aid` if they have arrived; others are dropped. */
static uint8_t *take_fetched(oca_client *cl, uint64_t aid, size_t *len) {
    uint64_t id; size_t n; uint8_t *d;
    while ((d = oca_model_take_attachment((oca_model *)oca_client_model(cl), &id, &n)) != NULL) {
        if (id == aid) { *len = n; return d; }
        free(d);
    }
    return NULL;
}

/* Take fetched image bytes for `aid` with the rung they were asked at. */
static uint8_t *take_image(oca_client *cl, uint64_t aid, size_t *len, uint8_t *rung) {
    uint64_t id; size_t n; uint8_t *d; uint8_t r;
    while ((d = oca_model_take_image((oca_model *)oca_client_model(cl), &id, &n, &r)) != NULL) {
        if (id == aid) { *len = n; *rung = r; return d; }
        free(d);
    }
    return NULL;
}

/* One look for `aid` at `rung` being `w` x `h`: asks when nothing is out, and
 * judges what came back by its own header and the rung it answers -- 0 while
 * nothing has come, so the first look asks and a later one judges. */
static int image_is(oca_client *cl, uint64_t aid, uint8_t rung, uint32_t w, uint32_t h, int *asked) {
    if (!*asked) { oca_client_fetch_image(cl, aid, rung); *asked = 1; }
    size_t n = 0;
    uint8_t got = 0;
    uint8_t *d = take_image(cl, aid, &n, &got);
    if (!d) return 0;
    *asked = 0;
    uint32_t iw = 0, ih = 0;
    int ok = ocd_preview_probe(d, n, &iw, &ih) == 0 && got == rung && iw == w && ih == h;
    free(d);
    return ok;
}

static const oca_msg *channel_msg_by_body(const oca_model *m, uint64_t cid, const char *body) {
    const oca_channel *ch = oca_model_channel((oca_model *)m, cid);
    for (size_t j = 0; ch && j < ch->n_msgs; j++)
        if (ch->msgs[j].body && strcmp(ch->msgs[j].body, body) == 0) return &ch->msgs[j];
    return NULL;
}

static uint64_t channel_attach(const oca_model *m, uint64_t cid, char *fn_out,
                               size_t fncap, uint64_t *size_out) {
    for (size_t i = 0; i < m->n_channels; i++) {
        if (m->channels[i].channel_id != cid) continue;
        for (size_t j = 0; j < m->channels[i].n_msgs; j++) {
            const oca_msg *msg = &m->channels[i].msgs[j];
            if (msg->n_attach > 0) {
                snprintf(fn_out, fncap, "%s", msg->attach[0].filename);
                if (size_out) *size_out = msg->attach[0].size;
                return msg->attach[0].id;
            }
        }
    }
    return 0;
}

/* Whole-file compare: does `path` hold exactly `data[0..len)`? */
static int file_matches(const char *path, const unsigned char *data, size_t len) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char buf[8192];
    size_t off = 0; int ok = 1;
    for (;;) {
        size_t got = fread(buf, 1, sizeof buf, f);
        if (got == 0) break;
        if (off + got > len || memcmp(buf, data + off, got) != 0) { ok = 0; break; }
        off += got;
    }
    fclose(f);
    return ok && off == len;
}

/* Workspace resolution (REQ-010/011). The pure pieces are tested here without
 * live DNS: normalization and the SRV-answer parser (fed a canned wire response).
 * A minimal DNS reply for `_openchime._tcp.acme.com` -> `srv.acme.com:8443`
 * (priority 10, weight 5), the answer name a compression pointer to the query. */
static const unsigned char SRV_ANSWER[] = {
    0x12,0x34, 0x81,0x80, 0x00,0x01, 0x00,0x01, 0x00,0x00, 0x00,0x00,   /* header */
    0x0a,'_','o','p','e','n','c','h','i','m','e', 0x04,'_','t','c','p',   /* qname */
    0x04,'a','c','m','e', 0x03,'c','o','m', 0x00,
    0x00,0x21, 0x00,0x01,                                                /* qtype SRV, qclass IN */
    0xc0,0x0c,                                                           /* answer name -> qname */
    0x00,0x21, 0x00,0x01, 0x00,0x00,0x01,0x2c, 0x00,0x14,                /* SRV, IN, ttl 300, rdlen 20 */
    0x00,0x0a, 0x00,0x05, 0x20,0xfb,                                     /* prio 10, weight 5, port 8443 */
    0x03,'s','r','v', 0x04,'a','c','m','e', 0x03,'c','o','m', 0x00       /* target srv.acme.com */
};

/* The sidebar helper (6): grouping, filter, sort, collapse — shared by
 * every frontend so the TUI and the GUI cannot disagree about what belongs
 * where. Built against a hand-made model, no daemon needed. */
/* What the daemon offers, folded into the model (REQ-295). Read-aloud is shown
 * only where CAPABILITIES names "tts", and the answer is replaced on every
 * connection rather than added to -- a client that reconnects to a daemon whose
 * voice data has gone must stop offering the feature, not keep the old yes. */
static int caps_fold(oca_model *m, const char *names) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CAPABILITIES;
    e.body = names ? strdup(names) : NULL;
    oca_model_apply(m, &e);
    free(e.body);
    return oca_model_tts_available(m);
}

/* A renamed custom emoji (REQ-072): the catalogue's old names resolve to the
 * same image, so a message body or a reaction naming `:shipit:` still shows it
 * after the emoji is called `:liftoff:`. Both go through oca_model_custom_emoji,
 * the one lookup every surface uses for a shortcode. */
static void emoji_ev(oca_model *m, const char *name, uint64_t aid, const char *aliases) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_EMOJI; e.message_id = aid; e.user_id = 2; e.created_at = 7;
    e.body = strdup(name);
    e.topic = aliases ? strdup(aliases) : NULL;
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body); free(e.topic);
}

/* A word diff (REQ-051's versions): words kept, taken out and put in, in
 * reading order, runs joined; a text too long is replaced whole. */
static void wd_text(const char *a, const char *b, char *out, size_t cap) {
    oca_wd_span sp[32];
    size_t n = oca_word_diff(a, b, sp, 32), o = 0;
    out[0] = '\0';
    for (size_t i = 0; i < n && i < 32; i++) {
        const char *src = sp[i].op == OCA_WD_ADDED ? b : a;
        o += (size_t)snprintf(out + o, cap - o, "%s%.*s%s", sp[i].op == OCA_WD_REMOVED ? "[-" : sp[i].op == OCA_WD_ADDED ? "{+" : "",
                              (int)sp[i].len, src + sp[i].start, sp[i].op == OCA_WD_REMOVED ? "-]" : sp[i].op == OCA_WD_ADDED ? "+}" : "");
    }
}
static void test_word_diff(void) {
    char t[256];
    wd_text("the meeting is at noon", "the meeting is at one", t, sizeof t);
    CHECK(!strcmp(t, "the meeting is at [-noon-]{+one+}"));
    wd_text("lunch at noon today", "lunch today", t, sizeof t);
    CHECK(!strcmp(t, "lunch [-at noon -]today"));
    wd_text("same", "same", t, sizeof t);
    CHECK(!strcmp(t, "same"));
    wd_text("", "new words", t, sizeof t);
    CHECK(!strcmp(t, "{+new words+}"));
    oca_wd_span sp[4];
    CHECK(oca_word_diff("a b", "a c", sp, 1) == 3);   /* counted past the room given */
    static char big[OCA_WD_MAX_WORDS * 2 + 8];
    for (int i = 0; i < OCA_WD_MAX_WORDS + 2; i++) { big[2 * i] = 'w'; big[2 * i + 1] = ' '; }
    CHECK(oca_word_diff(big, "w", sp, 4) == 2 && sp[0].op == OCA_WD_REMOVED && sp[1].op == OCA_WD_ADDED);
}

/* Channels to tidy up: joined channels, not DMs or group DMs, not archived,
 * that could be left, last visited more than thirty days ago; oldest first. */
static void tidy_ch(oca_model *m, uint64_t id, uint8_t kind, uint8_t joined, uint8_t may_leave,
                    uint8_t archived, uint64_t visit) {
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = id; e.op = kind; e.status = joined; e.is_public = 1;
    e.archived = archived; e.visit_known = 1; e.last_visit = visit; e.may_leave = may_leave;
    e.body = strdup("c");
    oca_model_apply(m, &e);
    free(e.body); free(e.topic);
}
static void test_tidy_candidates(void) {
    oca_model m; oca_model_init(&m);
    const uint64_t day = 24ull * 3600 * 1000, now = 100 * day;
    tidy_ch(&m, 1, OCW_CHANNEL_KIND,    1, 1, 0, now - 31 * day);   /* yes */
    tidy_ch(&m, 2, OCW_CHANNEL_KIND,    1, 1, 0, now - 29 * day);   /* visited this month */
    tidy_ch(&m, 3, OCW_CHANNEL_KIND_DM, 1, 1, 0, now - 90 * day);   /* a DM */
    tidy_ch(&m, 4, OCW_CHANNEL_KIND,    1, 0, 0, now - 90 * day);   /* in through a group */
    tidy_ch(&m, 5, OCW_CHANNEL_KIND,    0, 0, 0, 0);                /* not joined */
    tidy_ch(&m, 6, OCW_CHANNEL_KIND,    1, 1, 1, now - 90 * day);   /* archived */
    tidy_ch(&m, 7, OCW_CHANNEL_KIND,    1, 1, 0, now - 60 * day);   /* yes, and older */
    uint64_t ids[8] = { 0 };
    CHECK(oca_model_tidy_candidates(&m, now, ids, 8) == 2 && ids[0] == 7 && ids[1] == 1);
    CHECK(oca_model_tidy_candidates(&m, now, NULL, 0) == 2);   /* counted alone */
    CHECK(m.visits_known == 1);
    /* A group DM is a DM: left out with the rest. */
    {
        oca_ev g; memset(&g, 0, sizeof g);
        g.type = OCA_EV_CHANNEL; g.channel_id = 8; g.op = OCW_CHANNEL_KIND_DM; g.status = 1; g.visit_known = 1;
        g.last_visit = now - 90 * day; g.may_leave = 1; g.n_peers = 3; g.peers[0] = 1; g.peers[1] = 2; g.peers[2] = 3;
        oca_model_apply(&m, &g);
    }
    CHECK(oca_model_tidy_candidates(&m, now, NULL, 0) == 2);
    oca_model_free(&m);
}

/* The server's unread count, come after the newest message was read, is the
 * badge; marking the conversation read clears it, the read marker where it was. */
static void test_mark_read_server_count(void) {
    oca_model m; oca_model_init(&m);
    tidy_ch(&m, 1, OCW_CHANNEL_KIND, 1, 1, 0, 0);
    oca_channel *c = oca_model_channel(&m, 1);
    CHECK(c != NULL);
    if (!c) { oca_model_free(&m); return; }
    c->high_water = c->read_marker = 5;                  /* the newest, read here */
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 1; e.op = OCW_CHANNEL_KIND; e.status = 1; e.is_public = 1; e.count = 2;
    e.body = strdup("c");
    oca_model_apply(&m, &e);                             /* the server's count, sent before */
    free(e.body); free(e.topic);
    c = oca_model_channel(&m, 1);
    CHECK(c->unread == 2 && c->high_water == c->read_marker);
    oca_model_mark_read(&m, 1);
    CHECK(c->unread == 0 && c->read_marker == 5);
    oca_model_free(&m);
}

/* A visit made here before the server's list arrives is kept: the list's
 * older time does not offer the channel on screen for tidying. */
static void test_tidy_visit_kept(void) {
    oca_model m; oca_model_init(&m);
    const uint64_t day = 24ull * 3600 * 1000, now = 100 * day;
    tidy_ch(&m, 1, OCW_CHANNEL_KIND, 1, 1, 0, now - 31 * day);
    oca_model_channel(&m, 1)->last_visit = now;                 /* opened here */
    tidy_ch(&m, 1, OCW_CHANNEL_KIND, 1, 1, 0, now - 31 * day);  /* the list, sent before */
    CHECK(oca_model_channel(&m, 1)->last_visit == now && oca_model_tidy_candidates(&m, now, NULL, 0) == 0);
    tidy_ch(&m, 1, OCW_CHANNEL_KIND, 1, 1, 0, now + day);        /* a later visit elsewhere */
    CHECK(oca_model_channel(&m, 1)->last_visit == now + day);
    oca_model_free(&m);
}

static void test_emoji_aliases(void) {
    oca_model m; oca_model_init(&m);
    oca_ev b; memset(&b, 0, sizeof b); b.type = OCA_EV_EMOJI_BEGIN; oca_model_apply(&m, &b);
    emoji_ev(&m, "liftoff", 11, "shipit launch");
    emoji_ev(&m, "party", 12, NULL);
    CHECK(m.n_cemoji == 2 && m.cemoji[0].n_aliases == 2 && m.cemoji[0].created_at == 7);
    /* The name, and each old name, show the same image; another emoji's do not. */
    CHECK(oca_model_custom_emoji(&m, "liftoff") == 11);
    CHECK(oca_model_custom_emoji(&m, "shipit") == 11);   /* a message body's :shipit: */
    CHECK(oca_model_custom_emoji(&m, "launch") == 11);   /* a reaction stored as :launch: */
    CHECK(oca_model_custom_emoji(&m, "party") == 12);
    CHECK(oca_model_custom_emoji(&m, "nothing") == 0);
    /* A new catalogue replaces the old: a deleted emoji's old names go with it. */
    oca_model_apply(&m, &b);
    emoji_ev(&m, "party", 12, NULL);
    CHECK(oca_model_custom_emoji(&m, "shipit") == 0);
    oca_model_free(&m);
}

/* Signed in again, nobody else is present until the new session says so: the
 * presence from before the line dropped is not shown as current. */
static void test_presence_after_reconnect(void) {
    oca_model m; oca_model_init(&m);
    oca_ev a; memset(&a, 0, sizeof a); a.type = OCA_EV_AUTH_OK; a.user_id = 1;
    oca_model_apply(&m, &a);
    oca_ev p; memset(&p, 0, sizeof p); p.type = OCA_EV_PRESENCE; p.user_id = 2; p.status = OCW_PRESENCE_ONLINE;
    oca_model_apply(&m, &p);
    CHECK(oca_model_presence_of(&m, 2) == OCW_PRESENCE_ONLINE);
    oca_model_apply(&m, &a);                                    /* back after a drop */
    CHECK(oca_model_presence_of(&m, 2) == OCW_PRESENCE_OFFLINE && oca_model_presence_of(&m, 1) == OCW_PRESENCE_ONLINE);
    oca_model_apply(&m, &p);                                    /* and said again */
    CHECK(oca_model_presence_of(&m, 2) == OCW_PRESENCE_ONLINE);
    oca_model_free(&m);
}

/* The settings bucket is synced once its snapshot is whole: read between the
 * BEGIN and its entries, a stored value would look missing. An empty snapshot
 * is whole at its BEGIN. */
static void setting_ev(oca_model *m, const char *key, const char *value) {
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_SETTING;
    snprintf(e.author_name, sizeof e.author_name, "%s", key);
    e.body = strdup(value);
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body);
}

static void test_settings_snapshot_whole(void) {
    oca_model m; oca_model_init(&m);
    oca_ev b; memset(&b, 0, sizeof b); b.type = OCA_EV_SETTINGS_BEGIN; b.n_settings = 2;
    oca_model_apply(&m, &b);
    CHECK(!m.settings_synced);
    setting_ev(&m, "compose.emoticons", "off");
    CHECK(!m.settings_synced && !oca_model_setting(&m, "prefs"));
    setting_ev(&m, "prefs", "t:1;N:1");
    CHECK(m.settings_synced && oca_model_setting(&m, "prefs") &&
          strcmp(oca_model_setting(&m, "prefs"), "t:1;N:1") == 0);
    /* Another in its place: nothing it has too is ever missing, and what it has not goes. */
    b.n_settings = 2;
    oca_model_apply(&m, &b);
    CHECK(oca_model_setting(&m, "prefs") && oca_model_setting(&m, "compose.emoticons"));
    setting_ev(&m, "tour_done", "1");
    CHECK(oca_model_setting(&m, "prefs") && strcmp(oca_model_setting(&m, "prefs"), "t:1;N:1") == 0);
    setting_ev(&m, "prefs", "t:2");
    CHECK(strcmp(oca_model_setting(&m, "prefs"), "t:2") == 0 && oca_model_setting(&m, "tour_done") && !oca_model_setting(&m, "compose.emoticons"));
    oca_model_free(&m);

    oca_model_init(&m);
    b.n_settings = 0;
    oca_model_apply(&m, &b);
    CHECK(m.settings_synced && !oca_model_setting(&m, "prefs"));
    oca_model_free(&m);
}

/* One CALL_STATE as the core turns it into an event: call `id`, started at
 * `at`, with `in` in it and `asked` asked (0 for nobody), or ended. */
static void call_state_ev(oca_model *m, uint64_t id, uint64_t at, uint64_t in, uint64_t asked, int ended) {
    oca_ev *e = oca_ev_new(OCA_EV_CALL_STATE);
    if (!e || !(e->call = calloc(1, sizeof *e->call))) { oca_ev_free(e); return; }
    e->call->call_id = id; e->call->starter = 7; e->call->started_at = at; e->call->ended = (uint8_t)ended;
    if (in) { e->call->parts[0] = in; e->call->n_parts = 1; }
    if (asked) { e->call->invited[0] = asked; e->call->n_invited = 1; }
    oca_model_apply(m, e);
    oca_ev_free(e);
}

/* Missed calls not yet seen (CALLS.md §2): a call this user was asked to and
 * that ended without them is counted; one they took, or declined (which takes
 * them off the asked list), is not; a history row marked missed counts when it
 * is newer than what was last seen; seeing them clears the count, and nothing
 * older than that is counted again. */
/* Several invited at once: each answer paired with its address in order,
 * created or refused, and one text naming both. */
static void test_invite_batch(void) {
    oca_model m; oca_model_init(&m);
    oca_model_invite_batch_begin(&m, 2);
    oca_model_invite_asked(&m, "a@example.test");
    oca_model_invite_asked(&m, "b@example.test");
    CHECK(!oca_model_invite_batch_done(&m));
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_INVITE; e.body = (char *)"0000"; e.op = OCW_ROLE_MEMBER;
    oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_ERROR; e.body = (char *)"admin op rejected";
    oca_model_apply(&m, &e);
    CHECK(oca_model_invite_batch_done(&m) && oca_model_invite_batch_created(&m) == 1);
    char t[2000];
    CHECK(oca_model_invitation_batch_text(&m, "ws.example.test", t, sizeof t) > 0);
    CHECK(strstr(t, "Invited: a@example.test\n") && strstr(t, "Not invited: b@example.test (admin op rejected)"));
    CHECK(strstr(t, "the address you were invited at"));
    /* An answer after the batch is not taken for one of it. */
    oca_model_invite_batch_end(&m);
    CHECK(!oca_model_invite_batch_done(&m));
    oca_model_free(&m);
}

/* Away when idle: over the time, away; input, back; off, never; a manual away
 * left alone. */
static void test_idle_presence(void) {
    CHECK(oca_idle_presence(4 * 60000u, 5, 0, 0) == OCA_IDLE_NONE);       /* under: as is */
    CHECK(oca_idle_presence(5 * 60000u, 5, 0, 0) == OCA_IDLE_AWAY);       /* over: away */
    CHECK(oca_idle_presence(6 * 60000u, 5, 0, 1) == OCA_IDLE_NONE);       /* already */
    CHECK(oca_idle_presence(1000, 5, 0, 1) == OCA_IDLE_ONLINE);           /* input: back */
    CHECK(oca_idle_presence(3600000u, 0, 0, 0) == OCA_IDLE_NONE);         /* off */
    CHECK(oca_idle_presence(3600000u, 5, 1, 0) == OCA_IDLE_NONE);         /* hers: left */
    CHECK(oca_idle_presence(1000, 5, 1, 0) == OCA_IDLE_NONE);
}

/* Focus: started over a status, ended to put it back; a status changed during
 * it left alone; run out on time; until turned off, never. */
static void test_focus(void) {
    oca_focus f = { 0 };
    oca_focus_start(&f, 30, 1000, "\xF0\x9F\x8D\x94", "Lunch", 99);
    CHECK(f.active && f.until_ms == 1000 + 30 * 60000u && !strcmp(f.prev_text, "Lunch") && f.prev_expires == 99);
    CHECK(!oca_focus_expired(&f, 1000 + 29 * 60000u) && oca_focus_expired(&f, 1000 + 30 * 60000u));
    CHECK(oca_focus_end(&f, OCA_FOCUS_TEXT) == 1 && !f.active);         /* still "Focusing": put back */
    oca_focus_start(&f, 60, 0, "", "", 0);
    CHECK(oca_focus_end(&f, "In a meeting") == 0);                      /* changed meanwhile: left */
    oca_focus_start(&f, 0, 5000, "", "Lunch", 0);
    CHECK(f.until_ms == 0 && !oca_focus_expired(&f, 5000 + 7ull * 86400000u));   /* until turned off */
    oca_focus_start(&f, 30, 0, OCA_FOCUS_EMOJI, OCA_FOCUS_TEXT, 0);       /* again, during: keeps the first's */
    CHECK(!strcmp(f.prev_text, "Lunch"));
}

/* The automatic "In a call" status: set on joining with none of your own,
 * cleared on leaving only when it is still the automatic one. */
static void test_auto_status_call(void) {
    CHECK(oca_auto_status_call(1, "", "", 1, 0) == OCA_AUTO_STATUS_SET);
    CHECK(oca_auto_status_call(1, "\xF0\x9F\x8D\x94", "Lunch", 1, 0) == OCA_AUTO_STATUS_NONE);   /* her own: left */
    CHECK(oca_auto_status_call(1, "", "", 0, 0) == OCA_AUTO_STATUS_NONE);                            /* turned off */
    CHECK(oca_auto_status_call(0, OCA_AUTO_STATUS_EMOJI, OCA_AUTO_STATUS_TEXT, 1, 1) == OCA_AUTO_STATUS_CLEAR);
    CHECK(oca_auto_status_call(0, "", "Back soon", 1, 1) == OCA_AUTO_STATUS_NONE);  /* changed during the call: left */
    CHECK(oca_auto_status_call(0, OCA_AUTO_STATUS_EMOJI, OCA_AUTO_STATUS_TEXT, 1, 0) == OCA_AUTO_STATUS_NONE);   /* another device's */
}

/* The read position from what has been on screen: forward only. */
static void test_read_upto(void) {
    const uint64_t on[] = { 41, 43, 42 };
    CHECK(oca_read_upto(on, 3, 40) == 43);      /* the newest seen */
    CHECK(oca_read_upto(on, 3, 50) == 50);      /* never back */
    CHECK(oca_read_upto(NULL, 0, 7) == 7);      /* nothing on screen: as it was */
}

/* Smart punctuation as typed: the replacement for what is typed at the caret. */
static void test_smart_punct(void) {
    char out[16]; size_t st = 99;
    CHECK(oca_smart_punct_typed(0, "say ", 4, 4, '"', &st, out, sizeof out) == 0);                    /* off */
    CHECK(oca_smart_punct_typed(1, "say ", 4, 4, '"', &st, out, sizeof out) == 1 && st == 4 && !strcmp(out, "\xE2\x80\x9C"));
    CHECK(oca_smart_punct_typed(1, "say \xE2\x80\x9Chi", 9, 9, '"', &st, out, sizeof out) == 1 && !strcmp(out, "\xE2\x80\x9D"));
    CHECK(oca_smart_punct_typed(1, "", 0, 0, '\'', &st, out, sizeof out) == 1 && !strcmp(out, "\xE2\x80\x98"));
    CHECK(oca_smart_punct_typed(1, "it", 2, 2, '\'', &st, out, sizeof out) == 1 && !strcmp(out, "\xE2\x80\x99"));   /* it’s */
    CHECK(oca_smart_punct_typed(1, "(", 1, 1, '"', &st, out, sizeof out) == 1 && !strcmp(out, "\xE2\x80\x9C"));
    CHECK(oca_smart_punct_typed(1, "a -", 3, 3, '-', &st, out, sizeof out) == 1 && st == 2 && !strcmp(out, "\xE2\x80\x94"));
    CHECK(oca_smart_punct_typed(1, "b..", 3, 3, '.', &st, out, sizeof out) == 1 && st == 1 && !strcmp(out, "\xE2\x80\xA6"));
    CHECK(oca_smart_punct_typed(1, "b.", 2, 2, '.', &st, out, sizeof out) == 0);                     /* two dots: not yet */
    CHECK(oca_smart_punct_typed(1, "x -", 3, 3, '>', &st, out, sizeof out) == 1 && st == 2 && !strcmp(out, "\xE2\x86\x92"));
    CHECK(oca_smart_punct_typed(1, "x <", 3, 3, '-', &st, out, sizeof out) == 1 && st == 2 && !strcmp(out, "\xE2\x86\x90"));
    CHECK(oca_smart_punct_typed(1, "x =", 3, 3, '>', &st, out, sizeof out) == 1 && st == 2 && !strcmp(out, "\xE2\x87\x92"));
    CHECK(oca_smart_punct_typed(1, "plain", 5, 5, 'x', &st, out, sizeof out) == 0);
    /* Never in code: an open backtick, a closed span, a fence. */
    CHECK(oca_smart_punct_typed(1, "`a -", 4, 4, '-', &st, out, sizeof out) == 0);
    CHECK(oca_smart_punct_typed(1, "```\nsay ", 8, 8, '"', &st, out, sizeof out) == 0);
    CHECK(oca_smart_punct_setting_on("on") && !oca_smart_punct_setting_on("off") && !oca_smart_punct_setting_on(NULL));
}

/* The workspace's channel name prefixes, as the setting carries them. */
static void test_channel_prefixes(void) {
    oca_channel_prefix p[OCA_CHANNEL_PREFIX_MAX];
    int n = oca_channel_prefixes_parse("help-:Questions and support,proj-:A project,team-:A team's own channel", p, OCA_CHANNEL_PREFIX_MAX);
    CHECK(n == 3 && !strcmp(p[0].prefix, "help-") && !strcmp(p[0].desc, "Questions and support") &&
          !strcmp(p[2].prefix, "team-") && !strcmp(p[2].desc, "A team's own channel"));
    /* No prefix, or one over 20 characters: skipped. No description: kept, bare. */
    n = oca_channel_prefixes_parse(":nothing,abcdefghijklmnopqrstu-:too long,ops-", p, OCA_CHANNEL_PREFIX_MAX);
    CHECK(n == 1 && !strcmp(p[0].prefix, "ops-") && p[0].desc[0] == '\0');
    /* At most eight; empty: none. */
    n = oca_channel_prefixes_parse("a:1,b:2,c:3,d:4,e:5,f:6,g:7,h:8,i:9", p, OCA_CHANNEL_PREFIX_MAX);
    CHECK(n == 8 && !strcmp(p[7].prefix, "h"));
    CHECK(oca_channel_prefixes_parse("", p, OCA_CHANNEL_PREFIX_MAX) == 0 && oca_channel_prefixes_parse(NULL, p, OCA_CHANNEL_PREFIX_MAX) == 0);
}

/* Activity's From: a person's item for People, an agent's for Agents, the
 * workspace's own notice for Anyone alone. */
static void user_ev(oca_model *m, uint64_t uid, const char *name, uint8_t agent, uint8_t system) {
    oca_ev *e = oca_ev_new(OCA_EV_USER);
    if (!e) return;
    e->user_id = uid; e->body = strdup(name); e->user_agent = agent; e->user_system = system;
    oca_model_apply(m, e);
    oca_ev_free(e);
}

/* An app's bot is marked one on the roster; a message only you see is kept
 * apart from what is stored -- the transcript and its unread count untouched
 * -- newest last, the oldest going past the cap, and put away by its id. */
static void test_app_bot_and_ephemeral(void) {
    oca_model m; oca_model_init(&m);
    oca_ev *e = oca_ev_new(OCA_EV_USER);
    e->user_id = 9; e->body = strdup("Standup"); e->user_bot = 1;
    oca_model_apply(&m, e);
    oca_ev_free(e);
    user_ev(&m, 3, "helper", 1, 0);
    CHECK(oca_model_user_is_bot(&m, 9) && !oca_model_user_is_agent(&m, 9));
    CHECK(!oca_model_user_is_bot(&m, 3) && oca_model_user_is_agent(&m, 3) && !oca_model_user_is_bot(&m, 77));
    CHECK(oca_model_ephemeral(&m, 5) == NULL);
    for (int i = 0; i < OCA_EPHEMERAL_MAX + 2; i++) {
        e = oca_ev_new(OCA_EV_EPHEMERAL);
        e->message_id = 100 + (uint64_t)i; e->channel_id = i % 2 ? 6 : 5; e->author_id = 9; e->server_time = 1000;
        char said[24]; snprintf(said, sizeof said, "psst %d", i);
        e->body = strdup(said);
        oca_model_apply(&m, e);
        CHECK(e->body == NULL);                       /* taken */
        oca_ev_free(e);
    }
    CHECK(m.n_ephemerals == OCA_EPHEMERAL_MAX && m.ephemerals[0].id == 102);
    const oca_ephemeral *x = oca_model_ephemeral(&m, 5);
    CHECK(x && x->id == 116 && x->author_id == 9 && strcmp(x->body, "psst 16") == 0);
    const oca_channel *c = oca_model_channel(&m, 5);
    CHECK(!c || (c->n_msgs == 0 && c->unread == 0));
    oca_model_ephemeral_dismiss(&m, 116);
    x = oca_model_ephemeral(&m, 5);
    CHECK(m.n_ephemerals == OCA_EPHEMERAL_MAX - 1 && x && x->id == 114);
    oca_model_ephemeral_dismiss(&m, 4242);            /* none such: nothing */
    CHECK(m.n_ephemerals == OCA_EPHEMERAL_MAX - 1);
    oca_model_free(&m);
}

/* Apps' commands (docs/details/APPS.md §6): told for a conversation, they
 * complete at a leading `/` -- one app's alone by its name, one two apps
 * have by "/app/name" -- and a line naming one there is a run; elsewhere, or
 * before the list has come, or "/me" and "/todo", it is a message. */
static void test_app_commands(void) {
    oca_model m; oca_model_init(&m);
    oca_completion out[8]; int rs = -1, kind = -1;
    CHECK(oca_complete(&m, "/st", out, 8, &rs, &kind) == 0);                  /* nothing told yet */
    CHECK(oca_model_command_match(&m, 5, "/standup now") == NULL);
    oca_ev *e = oca_ev_new(OCA_EV_APP_COMMANDS);
    e->channel_id = 5;
    e->n_app_cmds = 4;
    e->app_cmds = calloc(4, sizeof *e->app_cmds);
    oca_app_cmd *a = e->app_cmds;
    a[0] = (oca_app_cmd){ 1, 91, OCW_APP_RUN_COMMAND, 1, 0, "standup", "Standup", "standup", "", "Post an update", "[today]" };
    a[1] = (oca_app_cmd){ 1, 91, OCW_APP_RUN_COMMAND, 0, 0, "standup", "Standup", "deploy", "", "Ship it", "" };
    a[2] = (oca_app_cmd){ 2, 92, OCW_APP_RUN_COMMAND, 0, 1, "ops", "Ops", "deploy", "", "Roll out", "" };
    a[3] = (oca_app_cmd){ 1, 91, OCW_APP_RUN_GLOBAL, 0, 0, "standup", "Standup", "New update", "new_update", "", "" };
    oca_model_apply(&m, e);
    CHECK(e->app_cmds == NULL);                                               /* taken */
    oca_ev_free(e);
    CHECK(m.app_cmds_have && m.app_cmds_channel == 5 && m.n_app_cmds == 4);

    size_t n = oca_complete(&m, "/st", out, 8, &rs, &kind);
    CHECK(n == 2 && kind == OCA_AC_COMMAND && rs == 0 && strcmp(out[0].repl, "/standup") == 0 &&
          strcmp(out[1].repl, "/standup/deploy") == 0 &&
          strcmp(out[0].disp, "/standup [today]  Post an update (Standup)") == 0);
    n = oca_complete(&m, "/", out, 8, &rs, &kind);
    CHECK(n == 3);                                                            /* the shortcut is no command */
    n = oca_complete(&m, "/ops/d", out, 8, &rs, &kind);
    CHECK(n == 1 && strcmp(out[0].repl, "/ops/deploy") == 0);
    n = oca_complete(&m, "/de", out, 8, &rs, &kind);
    CHECK(n == 0);                                                            /* two apps: named in full */
    CHECK(oca_complete(&m, "say /st", out, 8, &rs, &kind) == 0 || kind != OCA_AC_COMMAND);

    const oca_app_cmd *hit = oca_model_command_match(&m, 5, "/standup today was fine");
    CHECK(hit && hit->install_id == 1 && strcmp(hit->name, "standup") == 0);
    hit = oca_model_command_match(&m, 5, "/ops/deploy web");
    CHECK(hit && hit->install_id == 2);
    CHECK(oca_model_command_match(&m, 5, "/deploy web") == NULL);             /* no alias */
    CHECK(oca_model_command_match(&m, 5, "/standup/deploy") != NULL);
    CHECK(oca_model_command_match(&m, 6, "/standup") == NULL);                /* another conversation */
    CHECK(oca_model_command_match(&m, 5, "/home/me/notes.txt") == NULL);      /* a path, sent as written */
    CHECK(oca_model_command_match(&m, 5, "standup") == NULL);
    oca_model_free(&m);
    CHECK(m.app_cmds == NULL && !m.app_cmds_have);
}

/* An app's blocks (MESSAGE_BLOCKS) land on their message wherever it is held,
 * an empty list takes them away, and an ephemeral keeps its own. */
static void test_message_blocks(void) {
    oca_model m; oca_model_init(&m);
    oca_ev *e = oca_ev_new(OCA_EV_CHANNEL);
    e->channel_id = 5; e->body = strdup("general");
    oca_model_apply(&m, e);
    oca_ev_free(e);
    e = oca_ev_new(OCA_EV_MESSAGE);
    e->channel_id = 5; e->message_id = 70; e->author_id = 9; e->server_time = 1000; e->body = strdup("Standup");
    oca_model_apply(&m, e);
    oca_ev_free(e);
    const oca_channel *c = oca_model_channel(&m, 5);
    CHECK(c && c->n_msgs == 1 && c->msgs[0].blocks == NULL);
    e = oca_ev_new(OCA_EV_MESSAGE_BLOCKS);
    e->channel_id = 5; e->message_id = 70; e->blocks = strdup("[{\"type\":\"divider\"}]");
    oca_model_apply(&m, e);
    oca_ev_free(e);
    c = oca_model_channel(&m, 5);
    CHECK(c && c->n_msgs == 1 && c->msgs[0].blocks && !strcmp(c->msgs[0].blocks, "[{\"type\":\"divider\"}]"));
    e = oca_ev_new(OCA_EV_MESSAGE_BLOCKS);
    e->channel_id = 5; e->message_id = 70; e->blocks = strdup("");
    oca_model_apply(&m, e);
    oca_ev_free(e);
    CHECK(c && c->msgs[0].blocks == NULL);
    e = oca_ev_new(OCA_EV_EPHEMERAL);
    e->message_id = 3; e->channel_id = 5; e->author_id = 9; e->body = strdup("Standup"); e->blocks = strdup("[]");
    oca_model_apply(&m, e);
    CHECK(e->blocks == NULL);
    oca_ev_free(e);
    const oca_ephemeral *x = oca_model_ephemeral(&m, 5);
    CHECK(x && x->blocks && !strcmp(x->blocks, "[]"));
    oca_model_free(&m);
}

/* An app's views as the daemon tells them (APP_VIEW): a modal opened is the
 * only one, a push stacks, an update replaces in place, errors land on their
 * view, a close takes the pushed ones with it, a clear takes all; Home tabs,
 * one an app. The submitted values, as the frame carries them. */
static void view_ev(oca_model *m, uint8_t op, uint64_t id, uint64_t bot, const char *json, const char *errs) {
    oca_ev *e = oca_ev_new(OCA_EV_APP_VIEW);
    e->app_op = op; e->message_id = id; e->app_install = 2; e->app_bot = bot;
    e->body = strdup("Standup");
    e->blocks = strdup(json ? json : "");
    if (errs) e->app_errors = strdup(errs);
    oca_model_apply(m, e);
    oca_ev_free(e);
}

/* An external select's options (APPS.md §7.4): the request sent as the
 * frame, and the answer kept for that request only, taken once. */
static void test_app_options(void) {
    oca_model m; oca_model_init(&m);
    char *json = NULL, why[200];
    CHECK(oca_model_take_app_options(&m, 3, &json, why, sizeof why) == 0);
    oca_ev *e = oca_ev_new(OCA_EV_APP_OPTIONS);
    e->req_id = 3; e->blocks = strdup("{\"options\":[]}"); e->body = strdup("");
    oca_model_apply(&m, e);
    oca_ev_free(e);
    CHECK(oca_model_take_app_options(&m, 4, &json, why, sizeof why) == 0);
    CHECK(oca_model_take_app_options(&m, 3, &json, why, sizeof why) == 1 && json && !strcmp(json, "{\"options\":[]}") && !why[0]);
    free(json); json = NULL;
    CHECK(oca_model_take_app_options(&m, 3, &json, why, sizeof why) == 0);
    e = oca_ev_new(OCA_EV_APP_OPTIONS);
    e->req_id = 5; e->blocks = strdup(""); e->body = strdup("Shop did not answer in time.");
    oca_model_apply(&m, e);
    oca_ev_free(e);
    CHECK(oca_model_take_app_options(&m, 5, &json, why, sizeof why) == 1 && !json && !strcmp(why, "Shop did not answer in time."));
    oca_model_free(&m);
}

static void test_app_views(void) {
    oca_model m; oca_model_init(&m);
    CHECK(oca_model_modal(&m) == NULL);
    view_ev(&m, OCW_APP_VIEW_OPEN, 10, 5, "{\"a\":1}", NULL);
    CHECK(m.n_modals == 1 && oca_model_modal(&m)->id == 10 && !strcmp(oca_model_modal(&m)->app_name, "Standup"));
    view_ev(&m, OCW_APP_VIEW_PUSH, 11, 5, "{\"b\":1}", NULL);
    view_ev(&m, OCW_APP_VIEW_PUSH, 12, 5, "{\"c\":1}", NULL);
    CHECK(m.n_modals == 3 && oca_model_modal(&m)->id == 12);
    view_ev(&m, OCW_APP_VIEW_ERRORS, 11, 5, NULL, "{\"note\":\"Say more\"}");
    CHECK(m.modals[1].errors && strstr(m.modals[1].errors, "Say more") && !m.modals[2].errors);
    view_ev(&m, OCW_APP_VIEW_UPDATE, 11, 5, "{\"b\":2}", NULL);
    CHECK(!strcmp(m.modals[1].json, "{\"b\":2}") && !m.modals[1].errors);
    view_ev(&m, OCW_APP_VIEW_CLOSE, 11, 5, NULL, NULL);
    CHECK(m.n_modals == 1 && oca_model_modal(&m)->id == 10);
    view_ev(&m, OCW_APP_VIEW_OPEN, 20, 5, "{}", NULL);
    CHECK(m.n_modals == 1 && oca_model_modal(&m)->id == 20);
    view_ev(&m, OCW_APP_VIEW_CLEAR, 20, 5, NULL, NULL);
    CHECK(m.n_modals == 0 && oca_model_modal(&m) == NULL);
    view_ev(&m, OCW_APP_VIEW_HOME, 30, 5, "{\"type\":\"home\"}", NULL);
    view_ev(&m, OCW_APP_VIEW_HOME, 31, 6, "{\"type\":\"home\",\"x\":1}", NULL);
    view_ev(&m, OCW_APP_VIEW_HOME, 30, 5, "{\"type\":\"home\",\"y\":1}", NULL);
    CHECK(m.n_homes == 2 && oca_model_home(&m, 5) && strstr(oca_model_home(&m, 5)->json, "\"y\"") && oca_model_home(&m, 7) == NULL);
    /* A picker's names as the daemon's ids. */
    static oca_member us[2];
    memset(us, 0, sizeof us);
    us[0].user_id = 3; snprintf(us[0].name, sizeof us[0].name, "Ada");
    us[1].user_id = 4; snprintf(us[1].name, sizeof us[1].name, "Bea"); us[1].disabled = 1;
    static oca_channel cs[2];
    memset(cs, 0, sizeof cs);
    cs[0].channel_id = 10; cs[0].name = (char *)"general"; cs[0].kind = OCW_CHANNEL_KIND;
    cs[1].channel_id = 11; cs[1].kind = OCW_CHANNEL_KIND_DM; cs[1].peer_id = 3;
    oca_member *ou = m.users; size_t onu = m.n_users; oca_channel *oc = m.channels; size_t onc = m.n_channels;
    m.users = us; m.n_users = 2; m.channels = cs; m.n_channels = 2;
    char ids[128], why[96];
    CHECK(oca_views_pick(&m, OCT_EL_USERS_SELECT, 0, " @ada ", ids, sizeof ids, why, sizeof why) == 0 && !strcmp(ids, "U3"));
    CHECK(oca_views_pick(&m, OCT_EL_USERS_SELECT, 0, "Bea", ids, sizeof ids, why, sizeof why) == -1 && !strcmp(why, "no person is named Bea"));
    CHECK(oca_views_pick(&m, OCT_EL_CONVERSATIONS_SELECT, 1, "#General, Ada", ids, sizeof ids, why, sizeof why) == 0 && !strcmp(ids, "C10\nD11"));
    CHECK(oca_views_pick(&m, OCT_EL_CHANNELS_SELECT, 0, "general, Ada", ids, sizeof ids, why, sizeof why) == -1);
    CHECK(oca_views_pick(&m, OCT_EL_CHANNELS_SELECT, 0, "", ids, sizeof ids, why, sizeof why) == 0 && !ids[0]);
    m.users = ou; m.n_users = onu; m.channels = oc; m.n_channels = onc;
    char *vals = NULL;
    CHECK(oca_views_value_add(&vals, 0, 0, "hi") == 0 && oca_views_value_add(&vals, 2, -1, "w\nc") == 0);
    CHECK(vals && !strcmp(vals, "0\x1f" "0\x1f" "hi\x1e" "2\x1f" "-1\x1f" "w\nc"));
    free(vals);
    oca_model_free(&m);
}

/* Every template is whole: what it fills fits the daemon's limits, its message
 * is there to be pinned, and each sets what its name says. */
static void test_channel_templates(void) {
    static const char *const NAMES[] = { "Project", "Help requests", "Team", "Announcements", "Bug triage", "Onboarding" };
    size_t n = 0;
    for (const oca_channel_template *t; (t = oca_channel_template_at(n)); n++) {
        CHECK(n < 6 && !strcmp(t->name, NAMES[n]));
        CHECK(t->topic[0] && strlen(t->topic) <= OCW_MAX_TOPIC && !strchr(t->topic, '\n'));
        CHECK(t->description[0] && strlen(t->description) <= OCW_MAX_DESCRIPTION);
        CHECK(t->pinned[0] && strlen(t->pinned) <= OCW_MAX_BODY_SIZE);
        CHECK(t->managers_post == !strcmp(t->name, "Announcements"));
        CHECK(t->n_bookmarks == (!strcmp(t->name, "Project") ? 2 : 0));
        for (int i = 0; i < t->n_bookmarks; i++) CHECK(t->bookmarks[i].title[0] && !strncmp(t->bookmarks[i].address, "https://", 8));
    }
    CHECK(n == 6);
    const oca_channel_template *p = oca_channel_template_at(0);
    CHECK(!strcmp(p->topic, "What we're building and by when") && !strcmp(p->bookmarks[0].title, "Plan") && !strcmp(p->bookmarks[1].title, "Tracker"));
    CHECK(strstr(oca_channel_template_at(1)->pinned, "How to ask") && strstr(oca_channel_template_at(2)->pinned, "Team norms"));
}

static void test_activity_from(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    user_ev(&m, 2, "bob", 0, 0);
    user_ev(&m, 3, "helper", 1, 0);
    user_ev(&m, 4, "OpenChime", 0, 1);
    oca_activity_view bob = { .kind = OCW_ACT_MENTION, .actor_id = 2 };
    oca_activity_view helper = { .kind = OCW_ACT_MENTION, .actor_id = 3 };
    oca_activity_view notice = { .kind = OCW_ACT_MENTION, .actor_id = 4 };
    CHECK(oca_model_activity_from(&m, &bob, OCA_ACT_FROM_ANYONE) && oca_model_activity_from(&m, &helper, OCA_ACT_FROM_ANYONE) &&
          oca_model_activity_from(&m, &notice, OCA_ACT_FROM_ANYONE));
    CHECK(oca_model_activity_from(&m, &bob, OCA_ACT_FROM_PEOPLE) && !oca_model_activity_from(&m, &helper, OCA_ACT_FROM_PEOPLE) &&
          !oca_model_activity_from(&m, &notice, OCA_ACT_FROM_PEOPLE));
    CHECK(!oca_model_activity_from(&m, &bob, OCA_ACT_FROM_AGENTS) && oca_model_activity_from(&m, &helper, OCA_ACT_FROM_AGENTS) &&
          !oca_model_activity_from(&m, &notice, OCA_ACT_FROM_AGENTS));
    oca_model_free(&m);
}

/* A preferred device: none, as preferred, gone, or there but not in use. */
static void test_audio_pref_check(void) {
    const uint32_t here[3] = { 11, 22, 33 };
    CHECK(oca_audio_pref_check(0, here, 3, 11) == OCA_APREF_NONE);
    CHECK(oca_audio_pref_check(22, here, 3, 22) == OCA_APREF_OK);
    CHECK(oca_audio_pref_check(44, here, 3, 11) == OCA_APREF_ABSENT);
    CHECK(oca_audio_pref_check(44, NULL, 0, 0) == OCA_APREF_ABSENT);
    CHECK(oca_audio_pref_check(33, here, 3, 11) == OCA_APREF_NOT_SELECTED);
}

static void test_missed_calls_model(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 5;
    call_state_ev(&m, 1, 1000, 7, 5, 0);   /* asked */
    call_state_ev(&m, 1, 1000, 0, 0, 1);   /* ...and over: missed */
    CHECK(m.n_call_missed == 1 && m.call_missed[0] == 1);
    call_state_ev(&m, 2, 2000, 7, 5, 0);   /* asked, */
    call_state_ev(&m, 2, 2000, 5, 0, 0);   /* joined, */
    call_state_ev(&m, 2, 2000, 0, 0, 1);   /* over: not missed */
    call_state_ev(&m, 3, 3000, 7, 5, 0);   /* asked, */
    call_state_ev(&m, 3, 3000, 7, 0, 0);   /* declined: off the list, */
    call_state_ev(&m, 3, 3000, 0, 0, 1);   /* over: not missed */
    CHECK(m.n_call_missed == 1);
    call_state_ev(&m, 1, 1000, 0, 0, 1);   /* the same end again: counted once */
    CHECK(m.n_call_missed == 1);
    /* Seen: cleared, and history older than then is not counted again. */
    oca_model_calls_seen(&m, 3500);
    CHECK(m.n_call_missed == 0 && m.call_missed_seen_ms == 3500);
    oca_ev *e = oca_ev_new(OCA_EV_CALL_HISTORY);
    if (e && (e->call_hist = calloc(1, sizeof *e->call_hist))) {
        e->call_hist->count = 3;
        e->call_hist->rows[0] = (oca_call_hist_view){ .call_id = 9, .started_at = 4000, .ended_at = 4100, .flags = OCW_CALL_HIST_MISSED };
        e->call_hist->rows[1] = (oca_call_hist_view){ .call_id = 8, .started_at = 3900, .ended_at = 3950, .flags = OCW_CALL_HIST_JOINED };
        e->call_hist->rows[2] = (oca_call_hist_view){ .call_id = 1, .started_at = 1000, .ended_at = 1100, .flags = OCW_CALL_HIST_MISSED };
        oca_model_apply(&m, e);
    }
    oca_ev_free(e);
    CHECK(m.n_call_missed == 1 && m.call_missed[0] == 9);
    oca_model_free(&m);
}

/* The message a "react to the newest" shortcut acts on (REQ-070): the newest that
 * can take a reaction, past a newer tombstone and a newer call event. */
static void lr_msg(oca_model *m, uint64_t ch, uint64_t id, uint8_t kind) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = ch; e.message_id = id; e.author_id = 2;
    e.server_time = 1000 + id; e.msg_kind = kind; e.body = strdup("said");
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
}
/* What the channel list had counted when a conversation was first seen, loaded
 * after, raises the notification mark past it; what came after the list does
 * not. */
static void test_notify_mark_listed(void) {
    oca_model m; oca_model_init(&m);
    for (uint64_t id = 1; id <= 3; id++) lr_msg(&m, 10, id, OCW_MSG_KIND_MESSAGE);   /* at 1001, 1002, 1003 */
    const oca_channel *c = oca_model_channel(&m, 10);
    CHECK(c && c->n_msgs == 3);
    CHECK(oca_model_notify_mark(c, 0, 1002) == 2);    /* only the third is new */
    CHECK(oca_model_notify_mark(c, 0, 0) == 0);       /* no listed time: the mark as it was */
    CHECK(oca_model_notify_mark(c, 3, 1002) == 3);    /* never lowered */
    CHECK(oca_model_notify_mark(c, 1, 1003) == 3);    /* all of it listed */
    oca_model_free(&m);
}
static void lr_delete(oca_model *m, uint64_t ch, uint64_t id) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_DELETE; e.channel_id = ch; e.message_id = id;
    oca_model_apply(m, &e);
}

static void test_last_reactable(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 5;
    lr_msg(&m, 10, 1, OCW_MSG_KIND_MESSAGE);     /* an ordinary message */
    lr_msg(&m, 10, 2, OCW_MSG_KIND_MESSAGE);     /* ...one tombstoned after it */
    lr_delete(&m, 10, 2);
    lr_msg(&m, 10, 3, OCW_MSG_KIND_CALL);        /* ...and a call event after that */
    const oca_channel *c = oca_model_channel(&m, 10);
    CHECK(c && c->n_msgs == 3 && c->msgs[1].deleted == 1 && c->msgs[2].kind == OCW_MSG_KIND_CALL);
    const oca_msg *r = oca_model_last_reactable(c);
    CHECK(r && r->message_id == 1);
    /* A channel of only those: nothing to react to. */
    lr_msg(&m, 11, 4, OCW_MSG_KIND_MESSAGE);
    lr_delete(&m, 11, 4);
    lr_msg(&m, 11, 5, OCW_MSG_KIND_CALL);
    c = oca_model_channel(&m, 11);
    CHECK(c && c->n_msgs == 2);
    CHECK(oca_model_last_reactable(c) == NULL);
    /* An empty channel, and none at all. */
    oca_channel empty;
    memset(&empty, 0, sizeof empty);
    CHECK(oca_model_last_reactable(&empty) == NULL);
    CHECK(oca_model_last_reactable(NULL) == NULL);
    oca_model_free(&m);
}

static void test_capabilities(void) {
    oca_model m; oca_model_init(&m);
    CHECK(oca_model_tts_available(&m) == 0);                 /* nothing said yet: nothing shown */
    /* Save compatible copy is offered only when the daemon says it exports. */
    CHECK(oca_model_export_available(&m) == 0);
    caps_fold(&m, "tts,h264-export");
    CHECK(oca_model_export_available(&m) == 1);
    caps_fold(&m, "tts");
    CHECK(oca_model_export_available(&m) == 0);
    CHECK(caps_fold(&m, "tts") == 1);
    CHECK(caps_fold(&m, "stt") == 0);                       /* replaced, not accumulated */
    CHECK(oca_model_has_capability(&m, OCW_CAP_STT) == 1);
    CHECK(caps_fold(&m, "stt,tts") == 1);                   /* order is not meaning */
    CHECK(caps_fold(&m, "ttsx,xtts,tt") == 0);              /* whole names only */
    CHECK(caps_fold(&m, "") == 0);                          /* the daemon offers nothing */
    CHECK(caps_fold(&m, "tts") == 1);
    CHECK(caps_fold(&m, NULL) == 0);
    CHECK(oca_model_has_capability(&m, "") == 0);
    oca_model_free(&m);
}

/* The daemon's build (SERVER_BUILD) for About: kept as said, and cleared by the
 * WORKSPACE_INFO it follows, so a daemon too old to send it shows none rather
 * than the build of the daemon before it. */
static void ev_body(oca_model *m, int type, const char *body) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = type;
    e.body = body ? strdup(body) : NULL;
    oca_model_apply(m, &e);
    free(e.body);
}

static void test_server_build(void) {
    oca_model m; oca_model_init(&m);
    CHECK(strcmp(oca_model_server_build(&m), "") == 0);      /* nothing said yet */
    ev_body(&m, OCA_EV_WORKSPACE_INFO, "Acme");
    ev_body(&m, OCA_EV_SERVER_BUILD, "74359c0");
    CHECK(strcmp(oca_model_server_build(&m), "74359c0") == 0);
    ev_body(&m, OCA_EV_WORKSPACE_INFO, "Acme");              /* the next connection */
    CHECK(strcmp(oca_model_server_build(&m), "") == 0);
    ev_body(&m, OCA_EV_SERVER_BUILD, NULL);
    CHECK(strcmp(oca_model_server_build(&m), "") == 0);
    oca_model_free(&m);
}

/* The deployment model a WORKSPACE_INFO names: 0 self-hosted, 1 managed. */
static void test_deployment_name(void) {
    oca_model m; oca_model_init(&m);
    CHECK(strcmp(oca_model_deployment_name(&m), "self-hosted") == 0);   /* nothing said yet */
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_WORKSPACE_INFO;
    e.status = 1;
    oca_model_apply(&m, &e);
    CHECK(strcmp(oca_model_deployment_name(&m), "managed") == 0);
    e.status = 0;
    oca_model_apply(&m, &e);
    CHECK(strcmp(oca_model_deployment_name(&m), "self-hosted") == 0);
    oca_model_free(&m);
}

/* Invitations in the model (REQ-033): which kind a workspace can redeem, from
 * its sign-in sources, and the text an INVITE_CREATED becomes -- by address, or
 * with the token -- with the workspace, how to sign in and the expiry. */
static void invite_created(oca_model *m, const char *token, uint8_t role, uint64_t expires_ms) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_INVITE;
    e.op = role;
    e.server_time = expires_ms;
    e.uses = 1;
    e.body = strdup(token);
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body);
}

/* A reset to send its person: the workspace, the code for the app's sign-in,
 * and the page's own link only where one is given (AUTH.md §2). */
/* A search result as the network thread hands it on: `status` is the page's
 * truncation, set on its last row only; message_id 0 is an empty page's end. */
static void search_ev(oca_model *m, uint64_t message_id, uint8_t status) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_SEARCH_RESULT;
    e.channel_id = 1; e.message_id = message_id; e.author_id = 2; e.server_time = message_id;
    e.status = status;
    if (message_id) e.body = strdup("hit");
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body);
}

/* "More below" is the latest page's: a truncated page sets it, a complete page
 * after it clears it, and so does an empty one (a "load more" that found
 * nothing), which adds no hit. */
static void test_search_truncated(void) {
    oca_model m; oca_model_init(&m);
    oca_model_search_begin(&m, "q");
    CHECK(m.search_answered == 0);                    /* asked, not yet answered */
    search_ev(&m, 10, 0); search_ev(&m, 11, 1);       /* a page of two, truncated */
    CHECK(m.search_answered == 1);
    CHECK(m.search_truncated == 1 && m.n_search == 2);
    search_ev(&m, 12, 0); search_ev(&m, 13, 0);       /* the next page, complete */
    CHECK(m.search_truncated == 0 && m.n_search == 4);
    search_ev(&m, 14, 1);                             /* truncated again */
    CHECK(m.search_truncated == 1);
    search_ev(&m, 0, 0);                              /* an empty page */
    CHECK(m.search_truncated == 0 && m.n_search == 5);
    /* A query that matches nothing is answered too: an empty page, no hits. */
    oca_model_search_begin(&m, "nothing");
    CHECK(m.search_answered == 0 && m.n_search == 0);
    search_ev(&m, 0, 0);
    CHECK(m.search_answered == 1 && m.n_search == 0);
    oca_model_free(&m);
}

/* Two asks for the Activity list in flight (All, then a filter chosen at once):
 * the first answer's rows and end are the superseded request's; the list is the
 * second's, and it is loading until the second's end. */
static void test_activity_superseded(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    oca_model_activity_begin(&m);                     /* All */
    oca_model_activity_begin(&m);                     /* Unreads, before All's answer */
    memset(&e, 0, sizeof e); e.type = OCA_EV_ACTIVITY; e.status = OCW_ACT_MENTION; e.message_id = 1; e.channel_id = 9; e.user_id = 2;
    oca_model_apply(&m, &e);                          /* All's row */
    memset(&e, 0, sizeof e); e.type = OCA_EV_ACTIVITY_END; oca_model_apply(&m, &e);
    CHECK(m.n_activity == 0 && m.activity_loading == 1);
    memset(&e, 0, sizeof e); e.type = OCA_EV_ACTIVITY; e.status = OCW_ACT_UNREAD; e.message_id = 2; e.channel_id = 9; e.user_id = 2;
    oca_model_apply(&m, &e);                          /* Unreads' row */
    memset(&e, 0, sizeof e); e.type = OCA_EV_ACTIVITY_END; oca_model_apply(&m, &e);
    CHECK(m.n_activity == 1 && m.activity && m.activity[0].kind == OCW_ACT_UNREAD && m.activity_loading == 0);
    /* A drop answers nothing that was asked: not loading for ever. */
    oca_model_activity_begin(&m);
    memset(&e, 0, sizeof e); e.type = OCA_EV_DISCONNECTED; oca_model_apply(&m, &e);
    CHECK(m.activity_pending == 0 && m.activity_loading == 0);
    oca_model_free(&m);
}

/* Typed emoticons (emoticon.h): a word of its own becomes its emoji; inside a
 * longer word, inside code, or with the setting off, nothing changes. */
static void test_emoticons(void) {
    char out[256];
    static const char *const PAIRS[][2] = {
        { ":)", "\xF0\x9F\x99\x82" }, { ":-)", "\xF0\x9F\x99\x82" }, { ":(", "\xF0\x9F\x99\x81" },
        { ":-(", "\xF0\x9F\x99\x81" }, { ":D", "\xF0\x9F\x98\x84" }, { ";)", "\xF0\x9F\x98\x89" },
        { ";-)", "\xF0\x9F\x98\x89" }, { ":P", "\xF0\x9F\x98\x9B" }, { ":p", "\xF0\x9F\x98\x9B" },
        { ":O", "\xF0\x9F\x98\xAE" }, { ":o", "\xF0\x9F\x98\xAE" }, { ":/", "\xF0\x9F\x98\x95" },
        { ":|", "\xF0\x9F\x98\x90" }, { ":'(", "\xF0\x9F\x98\xA2" }, { "<3", "\xE2\x9D\xA4\xEF\xB8\x8F" },
        { "</3", "\xF0\x9F\x92\x94" }, { "B)", "\xF0\x9F\x98\x8E" },
    };
    for (size_t i = 0; i < sizeof PAIRS / sizeof PAIRS[0]; i++) {
        char in[32], want[64];
        snprintf(in, sizeof in, "ok %s then", PAIRS[i][0]);
        snprintf(want, sizeof want, "ok %s then", PAIRS[i][1]);
        CHECK(oca_emoticon_convert(in, strlen(in), out, sizeof out) == 1 && strcmp(out, want) == 0);
    }
    /* At the start and the end of the text. */
    CHECK(oca_emoticon_convert(":) hi <3", 8, out, sizeof out) == 2 &&
          strcmp(out, "\xF0\x9F\x99\x82 hi \xE2\x9D\xA4\xEF\xB8\x8F") == 0);   /* contract: the converted bytes are the output */
    /* Not part of a longer word, and never an address. */
    CHECK(oca_emoticon_convert("a:)b x:) :)y", 12, out, sizeof out) == 0 && strcmp(out, "a:)b x:) :)y") == 0);
    CHECK(oca_emoticon_convert("see http://x.example", 20, out, sizeof out) == 0);
    /* Not in inline code, nor in a fenced block, closed or still being typed. */
    const char *code = "run `:)` and\n```\n:) <3\n```\nthen :)";
    CHECK(oca_emoticon_convert(code, strlen(code), out, sizeof out) == 1 &&
          strstr(out, "`:)`") && strstr(out, "\n:) <3\n") && strstr(out, "then \xF0\x9F\x99\x82"));   /* contract: code left byte for byte */
    const char *open_fence = "```\nx :)";
    CHECK(oca_emoticon_convert(open_fence, strlen(open_fence), out, sizeof out) == 0);
    const char *open_tick = "say `x :)";
    CHECK(oca_emoticon_convert(open_tick, strlen(open_tick), out, sizeof out) == 0);
    /* As a space is typed: the emoticon that ends at the caret, and its start. */
    size_t st = 99;
    const char *t = "well :-)";
    CHECK(oca_emoticon_before(t, strlen(t), strlen(t), &st) != NULL && st == 5);
    CHECK(oca_emoticon_before("x:)", 3, 3, &st) == NULL);
    CHECK(oca_emoticon_before("`a :)", 5, 5, &st) == NULL);
    /* Too small an output converts nothing. */
    char tiny[4];
    CHECK(oca_emoticon_convert("a :)", 4, tiny, sizeof tiny) == -1);
    /* The setting: off by default, a person's own, read from the synced bucket. */
    oca_model m; oca_model_init(&m);
    CHECK(oca_model_setting(&m, "compose.emoticons") == NULL);   /* off unless set */
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_SETTING;
    snprintf(e.author_name, sizeof e.author_name, "compose.emoticons"); e.body = strdup("on");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    free(e.body);
    const char *v = oca_model_setting(&m, "compose.emoticons");
    CHECK(v && strcmp(v, "on") == 0);
    /* With the setting off a typed emoticon stays as typed, on a space and on
     * send; unset reads as off. Each composer asks these same calls. */
    const char *typed = "ok :) then <3";
    size_t tl = strlen(typed);
    CHECK(oca_emoticon_setting_on(NULL) == 0 && oca_emoticon_setting_on("") == 0);
    CHECK(oca_emoticon_setting_on("off") == 0 && oca_emoticon_setting_on(v) == 1);
    CHECK(oca_emoticon_send(oca_emoticon_setting_on("off"), typed, tl, out, sizeof out) == 0 && strcmp(out, typed) == 0);
    CHECK(oca_emoticon_send(oca_emoticon_setting_on(NULL), typed, tl, out, sizeof out) == 0 && strcmp(out, typed) == 0);
    st = 99;
    CHECK(oca_emoticon_typed(0, "ok :)", 5, 5, &st) == NULL && st == 99);
    /* And on, the same calls convert. */
    CHECK(oca_emoticon_send(1, typed, tl, out, sizeof out) == 2 && strcmp(out, typed) != 0);
    CHECK(oca_emoticon_typed(1, "ok :)", 5, 5, &st) != NULL && st == 3);
    /* Off, a body too long for the output is refused, as when on. */
    CHECK(oca_emoticon_send(0, typed, tl, tiny, sizeof tiny) == -1);
    oca_model_free(&m);
}

static void test_reset_text(void) {
    oca_model m; oca_model_init(&m);
    char text[1024];
    CHECK(oca_model_reset_text(&m, "acme.example", NULL, text, sizeof text) == 0 && text[0] == '\0');
    char tok[65];
    memset(tok, 'a', 64); tok[64] = '\0';
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CREDENTIAL_RESET;
    e.user_id = 7;
    e.body = strdup(tok);
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    free(e.body);
    snprintf(m.workspace_name, sizeof m.workspace_name, "Acme");
    size_t n = oca_model_reset_text(&m, "acme.example", NULL, text, sizeof text);
    /* The facts the person needs, whatever the wording: the workspace by name
     * and address, and the code; no link where none was given. */
    CHECK(n > 0 && n == strlen(text));
    CHECK(strstr(text, "Acme") && strstr(text, "acme.example") && strstr(text, tok));
    CHECK(!strstr(text, "http"));
    /* With the page's link, the link too, whole -- and still the code. */
    const char *rlink = "https://acme.example/account/reset?t=aa";
    CHECK(oca_model_reset_text(&m, "acme.example", rlink, text, sizeof text) > 0);
    CHECK(strstr(text, rlink) && strstr(text, tok));
    oca_model_free(&m);
}

static void test_invitation_text(void) {
    oca_model m; oca_model_init(&m);
    char text[1024];
    /* Nothing said yet: both kinds are offered, and there is nothing to word. */
    CHECK(oca_model_offers_local(&m) && oca_model_offers_browser(&m));
    CHECK(oca_model_invitation_text(&m, "acme.example", NULL, text, sizeof text) == 0 && text[0] == '\0');

    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_SIGNIN_SOURCES;
    e.count = 1u << OCW_SOURCE_RELAY;                  /* managed: the relay alone */
    oca_model_apply(&m, &e);
    CHECK(oca_model_offers_browser(&m) && !oca_model_offers_local(&m));
    e.count = (1u << OCW_SOURCE_LOCAL) | (1u << OCW_SOURCE_RELAY);
    oca_model_apply(&m, &e);
    CHECK(oca_model_offers_browser(&m) && oca_model_offers_local(&m));
    e.count = 1u << OCW_SOURCE_LOCAL;
    oca_model_apply(&m, &e);
    CHECK(!oca_model_offers_browser(&m) && oca_model_offers_local(&m));

    snprintf(m.workspace_name, sizeof m.workspace_name, "Acme");
    /* By address: the token that comes back is zeros and is never shown. */
    oca_model_invite_asked(&m, "lee@partner.example");
    char zeros[2 * OCW_INVITE_TOKEN_LEN + 1];
    memset(zeros, '0', 2 * OCW_INVITE_TOKEN_LEN); zeros[2 * OCW_INVITE_TOKEN_LEN] = '\0';
    invite_created(&m, zeros, OCW_ROLE_MEMBER, 1760000000000ull);   /* 2025-10-09 08:53 UTC */
    CHECK(strcmp(m.invite_email, "lee@partner.example") == 0 && m.invite_asked_email[0] == '\0');
    size_t n = oca_model_invitation_text(&m, "acme.example", NULL, text, sizeof text);
    /* By address: the workspace by name and address, the address to sign in
     * as, the expiry -- and never the token, which is zeros here. */
    CHECK(n > 0 && n == strlen(text));
    CHECK(strstr(text, "Acme") && strstr(text, "acme.example"));
    CHECK(strstr(text, "lee@partner.example"));
    CHECK(strstr(text, "2025-10-09") && strstr(text, "08:53"));
    CHECK(!strstr(text, zeros));
    CHECK(oca_model_signin_provider(&m)[0] == '\0');
    /* With no provider known the text names none. */
    CHECK(!strstr(text, "Google") && !strstr(text, "Microsoft"));

    /* A source id that names a provider is said as that provider; any other --
     * the relay's own, an operator's connection -- keeps the wording generic. */
    CHECK(strcmp(oca_signin_provider_name("google", 6), "Google") == 0);
    CHECK(strcmp(oca_signin_provider_name("Microsoft", 9), "Microsoft") == 0);
    CHECK(oca_signin_provider_name("relay", 5) == NULL);
    CHECK(oca_signin_provider_name("googlex", 7) == NULL);
    CHECK(oca_signin_provider_name("google\n", 6) != NULL);   /* the length is what counts */
    CHECK(oca_signin_provider_name("goog", 4) == NULL && oca_signin_provider_name(NULL, 0) == NULL);
    e.count = 1u << OCW_SOURCE_OIDC;
    e.body = strdup("google\n");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    free(e.body); e.body = NULL;
    CHECK(strcmp(oca_model_signin_provider(&m), "Google") == 0);
    CHECK(oca_model_invitation_text(&m, "acme.example", NULL, text, sizeof text) > 0);
    CHECK(strstr(text, "Google") && !strstr(text, "Microsoft"));
    /* Two providers, each once, both named, apart. */
    e.body = strdup("google\nmicrosoft\nGoogle\n");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    free(e.body); e.body = NULL;
    {
        const char *pv = oca_model_signin_provider(&m);
        const char *g = strstr(pv, "Google"), *ms = strstr(pv, "Microsoft");
        CHECK(g && ms && g < ms && !strstr(g + 1, "Google"));
    }
    /* One source that does not say is enough to leave the provider unsaid. */
    e.body = strdup("google\nrelay\n");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    free(e.body); e.body = NULL;
    CHECK(oca_model_signin_provider(&m)[0] == '\0');
    CHECK(oca_model_invitation_text(&m, "acme.example", NULL, text, sizeof text) > 0 &&
          !strstr(text, "Google") && strstr(text, "lee@partner.example"));
    e.body = strdup("google\n");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    free(e.body); e.body = NULL;
    e.body = NULL;                                     /* a challenge with no browser source */
    e.count = 1u << OCW_SOURCE_LOCAL;
    oca_model_apply(&m, &e);
    CHECK(oca_model_signin_provider(&m)[0] == '\0');

    /* Asking again forgets the last: a frontend waiting for the answer cannot
     * take the old invitation for it. */
    oca_model_invite_asked(&m, NULL);
    CHECK(m.invite_token[0] == '\0' && oca_model_invitation_text(&m, "acme.example", NULL, text, sizeof text) == 0);
    /* A token: the one thing that must be in the text is the token itself,
     * with the workspace's address and the expiry. */
    invite_created(&m, "0a1b2c3d", OCW_ROLE_ADMIN, 1760000000000ull);
    CHECK(m.invite_email[0] == '\0');
    char admin_text[1024];
    CHECK(oca_model_invitation_text(&m, "acme.example", NULL, admin_text, sizeof admin_text) > 0);
    CHECK(strstr(admin_text, "0a1b2c3d") && strstr(admin_text, "acme.example") && strstr(admin_text, "2025-10-09"));
    /* The role is said: the same invitation as a member's reads otherwise. */
    m.invite_role = OCW_ROLE_MEMBER;
    CHECK(oca_model_invitation_text(&m, "acme.example", NULL, text, sizeof text) > 0 &&
          strstr(text, "0a1b2c3d") && strcmp(text, admin_text) != 0);
    m.invite_role = OCW_ROLE_ADMIN;
    /* A link (REQ-026), where the frontend has one: offered first, the token
     * after for the app. */
    const char *link = "https://acme.example/app/?invite=0a1b2c3d";
    CHECK(!strstr(admin_text, "https://"));
    CHECK(oca_model_invitation_text(&m, "acme.example", link, text, sizeof text) > 0);
    {
        const char *at_link = strstr(text, link), *at_tok = at_link ? strstr(at_link + strlen(link), "0a1b2c3d") : NULL;
        CHECK(at_link && at_tok);                 /* the link, then the token on its own */
    }
    /* How many may use it: once, up to seven (the number said: no other part
     * of this text has a 7), or anyone until it expires -- three different texts. */
    char once[1024], five[1024], any[1024];
    m.invite_uses = 1;
    CHECK(oca_model_invitation_text(&m, "acme.example", NULL, once, sizeof once) > 0);
    m.invite_uses = 7;
    CHECK(oca_model_invitation_text(&m, "acme.example", NULL, five, sizeof five) > 0 && strstr(five, "7"));
    CHECK(!strstr(once, "7"));
    m.invite_uses = 0;
    CHECK(oca_model_invitation_text(&m, "acme.example", NULL, any, sizeof any) > 0);
    CHECK(strcmp(once, five) != 0 && strcmp(once, any) != 0 && strcmp(five, any) != 0);
    m.invite_uses = 1;
    /* Cut to fit, never overrun. */
    char small[24];
    CHECK(oca_model_invitation_text(&m, "acme.example", NULL, small, sizeof small) == sizeof small - 1);
    oca_model_free(&m);
}

/* A summary in the model (REQ-310): the body read into an overview and items,
 * each with the messages it came from; only the answer to the open request
 * lands; a refusal keeps its sentence; and it is offered only with the
 * "summarize" capability. */
static void summary_answer(oca_model *m, uint32_t req, uint8_t status, const char *body) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_SUMMARY;
    e.req_id = req;
    e.status = status;
    e.channel_id = 10;
    e.span_start = 1000;
    e.span_end = 2000;
    e.body = body ? strdup(body) : NULL;
    oca_model_apply(m, &e);
    free(e.body);
}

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

static void test_summary_model(void) {
    static const char BODY[] =
        "{\"summary\":{\"overview\":{\"text\":\"" SV_OVERVIEW "\",\"refs\":[101]},\"topics\":["
        "{\"title\":\"Ticket \\\"6701\\\"\",\"text\":\"" SV_TOPIC "\",\"refs\":[100,101],"
        "\"count\":2,\"people\":[\"Ann\",\"" SV_BOB "\"],"
        "\"details\":[{\"text\":\"Ann asked Bob Stone to look\",\"refs\":[100]},{\"text\":\"" SV_DETAIL "\",\"refs\":[101]}]},"
        "{\"title\":\"\",\"text\":\"Caf\\u00e9 \\ud83d\\ude00\",\"refs\":[102],\"count\":1,\"people\":[],\"details\":[]}],"
        "\"attention\":[{\"kind\":\"question\",\"text\":\"Is 6701 fixed?\",\"refs\":[101]},"
        "{\"kind\":\"action\",\"text\":\"" SV_ACTION "\",\"refs\":[101]}],"
        "\"more\":[\"Lunch\",\"Parking\"]},"
        "\"posters\":[{\"id\":0,\"name\":\"PartsFisher\"},{\"id\":10,\"name\":\"Ann\"},{\"id\":11,\"name\":\"Bob Stone\"}],"
        "\"count\":525,"
        "\"sources\":{\"100\":{\"author\":\"Ann\",\"author_id\":10,\"at\":1000,\"parent\":0,\"text\":\"Bob, look at 6701?\"},"
        "\"101\":{\"author\":\"" SV_BOB "\",\"author_id\":11,\"at\":2000,\"parent\":100,\"text\":\"" SV_SAID "\"}}}";
    oca_summary_view v;
    CHECK(oca_summary_view_parse(BODY, strlen(BODY), &v) == 0);
    CHECK(!strcmp(v.overview, SV_OVERVIEW) && v.n_refs == 1 && v.refs[0] == 101);
    CHECK(v.n_topics == 2 && v.count == 525);
    CHECK(v.n_attention == 2 && v.attention[0].question && !v.attention[1].question &&
          !strcmp(v.attention[1].text, SV_ACTION) && v.attention[1].refs[0] == 101);
    CHECK(v.n_more == 2 && !strcmp(v.more[1], "Parking"));
    if (v.n_topics == 2) {
        CHECK(!strcmp(v.topics[0].title, "Ticket \"6701\"") && !strcmp(v.topics[0].text, SV_TOPIC));   /* contract: the fixture's own data, parsed back */
        CHECK(v.topics[0].n_refs == 2 && v.topics[0].n_details == 2 && v.topics[0].count == 2 &&
              v.topics[0].n_people == 2 && !strcmp(v.topics[0].people[1], SV_BOB));
        if (v.topics[0].n_details == 2)
            CHECK(!strcmp(v.topics[0].details[1].text, SV_DETAIL) && v.topics[0].details[1].n_refs == 1 &&
                  v.topics[0].details[1].refs[0] == 101);
        CHECK(!strcmp(v.topics[1].title, "") && !strcmp(v.topics[1].text, SV_CAFE) &&
              v.topics[1].n_details == 0);
    }
    CHECK(v.n_posters == 3 && v.posters[0].id == 0 && !strcmp(v.posters[0].name, "PartsFisher") && v.posters[2].id == 11);
    const oca_summary_source *src = oca_summary_source_of(&v, 101);
    CHECK(src && !strcmp(src->author, SV_BOB) && src->author_id == 11 && src->at == 2000 && src->parent == 100 &&
          !strcmp(src->text, SV_SAID));
    CHECK(oca_summary_source_of(&v, 102) == NULL);
    char ptext[96];
    oca_summary_posters_text(&v, ptext, sizeof ptext);
    {   /* every poster, in the summary's order */
        const char *p1 = strstr(ptext, "PartsFisher"), *p2 = p1 ? strstr(p1, "Ann") : NULL,
                   *p3 = p2 ? strstr(p2, SV_BOB) : NULL;
        CHECK(p1 && p2 && p3);
    }
    /* Names in the text are found whole, the longer first, not inside a word. */
    oca_summary_mention mn[4];
    size_t nmn = oca_summary_mentions(&v, "Ann asked Bob Stone; Annie and Bob did not.", mn, 4);
    CHECK(nmn == 2 && mn[0].start == 0 && mn[0].len == 3 && mn[0].poster == 1 && mn[1].start == 10 &&
          mn[1].len == 9 && mn[1].poster == 2);
    oca_summary_view_free(&v);
    CHECK(oca_summary_view_parse("not json", 8, &v) == -1 && v.n_topics == 0);
    CHECK(oca_summary_view_parse("{\"posters\":[]}", 14, &v) == -1);
    /* A body from before topics is not a summary this client reads. */
    CHECK(oca_summary_view_parse("{\"summary\":{\"overview\":\"x\",\"decisions\":[]}}", 44, &v) == -1);
    CHECK(oca_summary_view_parse("{\"summary\":{\"refs\":[],\"topics\":[]}}", 37, &v) == -1);   /* topics, no overview */

    /* A typed range is two local dates, the second day whole. */
    uint64_t rs = 0, re = 0, d0 = 0;
    CHECK(oca_summary_range_parse("2026-09-04 2026-09-14", &rs, &re) == 0 && re > rs);
    CHECK(re - rs >= 11ull * 86400000 - 3600000 && re - rs <= 11ull * 86400000 + 3600000);
    CHECK(oca_summary_date_parse("2026-09-04", &d0) == 0 && d0 == rs);
    CHECK(oca_summary_date_parse("2026-09-04x", &d0) == -1);
    /* A range's label holds its first day's and its last day's own labels; one
     * day's is that day's alone. */
    char lab[64], first[64], last[64];
    uint64_t d14 = 0;
    CHECK(oca_summary_date_parse("2026-09-14", &d14) == 0);
    oca_summary_dates(rs, rs + 86400000ull, first, sizeof first);
    oca_summary_dates(d14, d14 + 86400000ull, last, sizeof last);
    oca_summary_dates(rs, re, lab, sizeof lab);
    CHECK(first[0] && last[0] && strcmp(first, last) != 0);
    CHECK(strstr(lab, first) && strstr(lab, last) && strstr(lab, first) < strstr(lab, last));
    CHECK(strstr(first, "4") && strstr(last, "14"));
    CHECK(oca_summary_range_parse("2026-09-04 to 2026-09-04", &rs, &re) == 0);
    oca_summary_dates(rs, re, lab, sizeof lab);
    CHECK(!strcmp(lab, first));
    CHECK(oca_summary_range_parse("2026-09-14 2026-09-04", &rs, &re) == -1);   /* backwards */
    CHECK(oca_summary_range_parse("2026-02-30 2026-03-01", &rs, &re) == -1);   /* no such day */
    CHECK(oca_summary_range_parse("last week", &rs, &re) == -1);
    /* Every span has a name of its own. */
    {
        const uint8_t sc[] = { OCW_SUM_UNREAD, OCW_SUM_WEEK, OCW_SUM_RANGE, OCW_SUM_DAILY, OCW_SUM_TODAY };
        for (size_t i = 0; i < sizeof sc; i++) {
            CHECK(oca_summary_scope_name(sc[i]) && oca_summary_scope_name(sc[i])[0]);
            for (size_t j = 0; j < i; j++) CHECK(strcmp(oca_summary_scope_name(sc[i]), oca_summary_scope_name(sc[j])) != 0);
        }
    }
    /* The waiting title names the conversation, and a range by its dates. */
    char lab2[64];
    oca_summary_wait_title(OCW_SUM_UNREAD, 0, 0, "#general", lab, sizeof lab);
    oca_summary_wait_title(OCW_SUM_TODAY, 0, 0, "#general", lab2, sizeof lab2);
    CHECK(strstr(lab, "#general") && strstr(lab2, "#general") && strcmp(lab, lab2) != 0);
    oca_summary_wait_title(OCW_SUM_RANGE, rs, re, "@Ann", lab, sizeof lab);
    CHECK(strstr(lab, "@Ann") && strstr(lab, first));
    /* The range picker: the first click the first day, the second the last;
     * one before the first starts over, a day after today is not taken. */
    {
        oca_sumcal cal;
        uint64_t today = 0, a = 0, b = 0;
        CHECK(oca_summary_date_parse("2026-10-05", &today) == 0);
        oca_sumcal_init(&cal, today + 15ull * 3600000);
        CHECK(cal.today == today && cal.year == 2026 && cal.month == 10);
        uint64_t s28 = 0, o2 = 0, o7 = 0;
        oca_summary_date_parse("2026-09-28", &s28);
        oca_summary_date_parse("2026-10-02", &o2);
        oca_summary_date_parse("2026-10-07", &o7);
        CHECK(oca_sumcal_range(&cal, &a, &b) == -1);
        oca_sumcal_pick(&cal, o2);
        CHECK(cal.start == o2 && !cal.end && oca_sumcal_range(&cal, &a, &b) == -1);
        oca_sumcal_pick(&cal, s28);                 /* before the first: starts over */
        CHECK(cal.start == s28 && !cal.end);
        oca_sumcal_pick(&cal, o7);                  /* not yet happened: not taken */
        CHECK(!cal.end);
        oca_sumcal_pick(&cal, o2);
        CHECK(cal.end == o2 && oca_sumcal_range(&cal, &a, &b) == 0 && a == s28);
        oca_summary_dates(a, b, lab, sizeof lab);
        oca_summary_dates(s28, s28 + 86400000ull, first, sizeof first);
        oca_summary_dates(o2, o2 + 86400000ull, last, sizeof last);
        CHECK(strstr(lab, first) && strstr(lab, last) && strstr(lab, first) < strstr(lab, last));
        /* October 2026 starts on a Thursday: its 1st is the fifth cell; its
         * 31st the 35th. Shown one month earlier, it is the right one. */
        int yy, mm;
        uint64_t cells[42];
        oca_sumcal_month(&cal, 0, &yy, &mm, cells);
        CHECK(yy == 2026 && mm == 10 && cells[3] == 0 && cells[35] == 0);
        oca_summary_day_text(cells[4], lab, sizeof lab);
        CHECK(!strcmp(lab, "2026-10-01"));
        oca_summary_day_text(cells[34], lab, sizeof lab);
        CHECK(!strcmp(lab, "2026-10-31"));
        oca_sumcal_shift(&cal, -1);
        oca_sumcal_month(&cal, 1, &yy, &mm, cells);
        CHECK(yy == 2026 && mm == 10 && cells[4] != 0);
        oca_sumcal_month(&cal, 0, &yy, &mm, cells);
        CHECK(yy == 2026 && mm == 9);
    }
    /* When a source was posted, by the calendar. */
    /* The time of day is said on the clock asked for; today and yesterday are
     * said as such, not by date, and an older day by its date. */
    uint64_t noon = d0 + 12ull * 3600000;
    char today[64], yday[64], older[64], d1[64];
    oca_summary_when(noon + 22 * 60000 - 3600000, noon, 0, today, sizeof today);
    CHECK(strstr(today, "11:22"));
    oca_summary_when(noon - 86400000ull + 9 * 3600000, noon, 1, yday, sizeof yday);
    CHECK(strstr(yday, "21:00"));
    oca_summary_when(noon - 86400000ull + 9 * 3600000, noon, 0, lab, sizeof lab);
    CHECK(!strstr(lab, "21:00") && strstr(lab, "9:00"));          /* the 12-hour clock */
    oca_summary_when(noon - 3 * 86400000ull, noon, 0, older, sizeof older);
    oca_summary_dates(d0 - 3 * 86400000ull, d0 - 2 * 86400000ull, d1, sizeof d1);
    CHECK(strstr(older, "12:00") && strstr(older, d1));
    oca_summary_dates(d0, d0 + 86400000ull, lab, sizeof lab);
    CHECK(!strstr(today, lab));                                    /* today is not said by its date */
    oca_summary_dates(d0 - 86400000ull, d0, lab, sizeof lab);
    CHECK(!strstr(yday, lab));

    oca_model m; oca_model_init(&m);
    /* Nothing open: an answer is dropped. */
    summary_answer(&m, 1, OCW_SUM_OK, BODY);
    CHECK(!m.summary_open && m.summary.n_topics == 0);
    oca_model_summary_begin(&m, 10, OCW_SUM_WEEK, 0, 0, 2);
    CHECK(m.summary_open && m.summary_loading && m.summary_req == 2 && m.summary_position == -1);
    /* Its place in the daemon's queue follows SUMMARY_QUEUED; another request's
     * place is not its own. */
    {
        oca_ev q;
        memset(&q, 0, sizeof q);
        q.type = OCA_EV_SUMMARY_QUEUED;
        q.req_id = 2;
        q.count = 2;
        oca_model_apply(&m, &q);
        CHECK(m.summary_position == 2);
        char wt[96], wt1[96];
        oca_summary_wait_text(m.summary_position, wt, sizeof wt);
        CHECK(strstr(wt, "2") != NULL);            /* the place is said */
        q.req_id = 1;
        q.count = 0;
        oca_model_apply(&m, &q);
        CHECK(m.summary_position == 2);
        q.req_id = 2;
        oca_model_apply(&m, &q);
        CHECK(m.summary_position == 0);
        oca_summary_wait_text(1, wt1, sizeof wt1);
        CHECK(strstr(wt1, "1") && strcmp(wt1, wt) != 0);
        char starting[96], making[96];
        oca_summary_wait_text((int32_t)OCW_SUM_POS_STARTING, starting, sizeof starting);
        oca_summary_wait_text(0, making, sizeof making);
        CHECK(starting[0] && strcmp(starting, wt1) != 0 && strcmp(starting, making) != 0);
    }
    /* An answer to an earlier request is not this one. */
    summary_answer(&m, 1, OCW_SUM_OK, BODY);
    CHECK(m.summary_loading && m.summary.n_topics == 0);
    summary_answer(&m, 2, OCW_SUM_OK, BODY);
    CHECK(!m.summary_loading && m.summary_status == OCW_SUM_OK && m.summary.n_topics == 2 &&
          m.summary_start == 1000 && m.summary_end == 2000);
    /* A refusal keeps the daemon's sentence. */
    oca_model_summary_begin(&m, 10, OCW_SUM_UNREAD, 0, 0, 3);
    CHECK(m.summary.n_topics == 0);
    summary_answer(&m, 3, OCW_SUM_FORBIDDEN, SV_FAILED);
    CHECK(m.summary_status == OCW_SUM_FORBIDDEN && m.summary_error && !strcmp(m.summary_error, SV_FAILED));
    /* An OK body that is not a summary is a failure, said plainly. */
    oca_model_summary_begin(&m, 10, OCW_SUM_UNREAD, 0, 0, 4);
    summary_answer(&m, 4, OCW_SUM_OK, "garbage");
    CHECK(m.summary_status == OCW_SUM_FAILED && m.summary_error);
    /* Notices (SUMMARY_READY): each kept once however often told, given to a
     * toast once, and forgotten when opened or dismissed. */
    {
        oca_ev r;
        memset(&r, 0, sizeof r);
        r.type = OCA_EV_SUMMARY_READY;
        r.summary_id = 70; r.channel_id = 10; r.sum_scope = OCW_SUM_TODAY; r.status = OCW_SUM_OK;
        r.span_start = 1000; r.span_end = 2000; r.made_at = 3000;
        oca_model_apply(&m, &r);
        oca_model_apply(&m, &r);
        r.summary_id = 71; r.status = OCW_SUM_FAILED;
        oca_model_apply(&m, &r);
        CHECK(m.n_sum_notices == 2);
        oca_summary_notice n;
        CHECK(oca_model_summary_notice_take(&m, &n) == 1 && n.id == 70 && n.channel_id == 10 &&
              n.scope == OCW_SUM_TODAY && n.status == OCW_SUM_OK && n.made_at_ms == 3000);
        CHECK(oca_model_summary_notice_take(&m, &n) == 1 && n.id == 71 && n.status == OCW_SUM_FAILED);
        CHECK(oca_model_summary_notice_take(&m, &n) == 0);
        r.summary_id = 70; r.status = OCW_SUM_OK;
        oca_model_apply(&m, &r);                 /* told again at sign-in: no second toast */
        CHECK(oca_model_summary_notice_take(&m, &n) == 0);
        oca_model_summary_notice_drop(&m, 70);
        CHECK(m.n_sum_notices == 1 && oca_model_summary_notice(&m, 70) == NULL && oca_model_summary_notice(&m, 71));
        /* A notice names the conversation and the span, and a made one reads
         * otherwise than one that was not. */
        char t[160], tf[160];
        oca_summary_notice_title(OCW_SUM_OK, OCW_SUM_TODAY, 0, 0, "#kudos", t, sizeof t);
        CHECK(strstr(t, "#kudos") && strstr(t, oca_summary_scope_name(OCW_SUM_TODAY)));
        oca_summary_notice_title(OCW_SUM_FAILED, OCW_SUM_TODAY, 0, 0, "#kudos", tf, sizeof tf);
        CHECK(strstr(tf, "#kudos") && strstr(tf, oca_summary_scope_name(OCW_SUM_TODAY)) && strcmp(t, tf) != 0);
        oca_summary_notice_title(OCW_SUM_FAILED, OCW_SUM_WEEK, 0, 0, "#kudos", t, sizeof t);
        CHECK(strstr(t, "#kudos") && strstr(t, oca_summary_scope_name(OCW_SUM_WEEK)));
        oca_model_summary_notice_drop(&m, 71);
    }
    /* Each way of not being made has its headline. */
    {
        const char *u = oca_summary_fail_title(OCW_SUM_UNAVAILABLE), *f = oca_summary_fail_title(OCW_SUM_FORBIDDEN),
                   *x = oca_summary_fail_title(OCW_SUM_FAILED);
        CHECK(u && f && x && u[0] && f[0] && x[0] && strcmp(u, f) != 0 && strcmp(u, x) != 0 && strcmp(f, x) != 0);
    }
    /* A connection lost while it waits: it is asked again, from the start of
     * the queue; one already answered is not. */
    oca_model_summary_begin(&m, 10, OCW_SUM_TODAY, 0, 0, 5);
    {
        oca_ev q;
        memset(&q, 0, sizeof q);
        q.type = OCA_EV_SUMMARY_QUEUED;
        q.req_id = 5;
        q.count = 3;
        oca_model_apply(&m, &q);
        memset(&q, 0, sizeof q);
        q.type = OCA_EV_DISCONNECTED;
        oca_model_apply(&m, &q);
        CHECK(m.summary_resend && m.summary_loading && m.summary_position == -1);
        summary_answer(&m, 5, OCW_SUM_OK, BODY);
        oca_model_close_summary(&m);
        CHECK(!m.summary_resend);
        oca_model_summary_begin(&m, 10, OCW_SUM_TODAY, 0, 0, 6);
        summary_answer(&m, 6, OCW_SUM_OK, BODY);
        oca_model_apply(&m, &q);
        CHECK(!m.summary_resend);
    }
    oca_model_close_summary(&m);
    CHECK(!m.summary_open && !m.summary_error);
    /* Offered only where the daemon says so. */
    CHECK(oca_model_summarize_available(&m) == 0);
    caps_fold(&m, "tts,summarize");
    CHECK(oca_model_summarize_available(&m) == 1);
    caps_fold(&m, "tts");
    CHECK(oca_model_summarize_available(&m) == 0);
    oca_model_free(&m);
}

/* The overview of the summary the daemon sends in the summary test: the
 * test's own words, read back. */
#define CSUM_OVERVIEW "The ship date was set."

/* Pins folded into the model (REQ-230, ARCH-90): the inline flag on a message
 * and the separate pins overlay, which is fed by its own frames because a
 * pinned message is usually outside loaded history. */
static void test_pins(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;

    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 5; e.author_id = 2;
    e.server_time = 1000; e.body = strdup(T_PIN); oca_model_apply(&m, &e); free(e.body); e.body = NULL;

    oca_channel *c = oca_model_channel(&m, 10);
    CHECK(c && c->n_msgs == 1 && c->msgs[0].pinned == 0);

    memset(&e, 0, sizeof e);
    e.type = OCA_EV_PIN; e.channel_id = 10; e.message_id = 5; e.user_id = 7;
    e.op = 1; e.server_time = 2000; oca_model_apply(&m, &e);
    CHECK(c->msgs[0].pinned == 1 && c->msgs[0].pinned_by == 7 && c->msgs[0].pinned_at == 2000);

    /* An unpin clears the attribution too, so a frontend cannot render a stale
     * "pinned by" on an unpinned message. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_PIN; e.channel_id = 10; e.message_id = 5; e.user_id = 7; e.op = 0;
    oca_model_apply(&m, &e);
    CHECK(c->msgs[0].pinned == 0 && c->msgs[0].pinned_by == 0);

    /* A pin for a message we have not loaded is dropped, not a crash: it is the
     * normal case when another member pins far up the scroll. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_PIN; e.channel_id = 10; e.message_id = 9999; e.op = 1;
    oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_PIN; e.channel_id = 404; e.message_id = 5; e.op = 1;
    oca_model_apply(&m, &e);

    /* The overlay. Entries only land while it is open and for its channel — a
     * late frame from a previous open must not pollute the current one. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_PINNED_MSG; e.channel_id = 10; e.message_id = 5;
    e.body = strdup("ignored"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(m.n_pins == 0);

    oca_model_pinlist_begin(&m, 10);
    CHECK(m.pinlist_open && m.pinlist_loading && m.pinlist_channel == 10);

    memset(&e, 0, sizeof e);
    e.type = OCA_EV_PINNED_MSG; e.channel_id = 10; e.message_id = 5; e.author_id = 2;
    e.server_time = 1000; e.user_id = 7; e.pinned_at = 2000;
    e.body = strdup(T_PIN); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_PINNED_MSG; e.channel_id = 99; e.message_id = 6;
    e.body = strdup("other channel"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(m.n_pins == 1);
    CHECK(m.pins[0].message_id == 5 && m.pins[0].pinned_by == 7);
    CHECK(m.pins[0].pinned_at == 2000);       /* a ms stamp, not truncated to 32 bits */
    CHECK(m.pins[0].body && strcmp(m.pins[0].body, T_PIN) == 0);

    memset(&e, 0, sizeof e);
    e.type = OCA_EV_PINS_END; e.channel_id = 10; oca_model_apply(&m, &e);
    CHECK(m.pinlist_open && !m.pinlist_loading);   /* open, done loading, one row */

    /* Someone else unpinning drops the row from the open list, rather than
     * leaving an entry that does nothing when clicked. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_PIN; e.channel_id = 10; e.message_id = 5; e.op = 0;
    oca_model_apply(&m, &e);
    CHECK(m.n_pins == 0);

    oca_model_close_pinlist(&m);
    CHECK(!m.pinlist_open && m.n_pins == 0);

    /* A thread reply lives outside the channel's message list, so a pin on one
     * has to be applied there too — marking only the channel list left a pinned
     * reply looking unpinned, with a menu that could not unpin it. */
    m.thread_open = 1;
    m.thread_channel = 10;
    m.n_thread_msgs = 1;
    m.cap_thread_msgs = 1;
    m.thread_msgs = calloc(1, sizeof *m.thread_msgs);
    CHECK(m.thread_msgs != NULL);
    m.thread_msgs[0].message_id = 77;

    memset(&e, 0, sizeof e);
    e.type = OCA_EV_PIN; e.channel_id = 10; e.message_id = 77; e.user_id = 3;
    e.op = 1; e.server_time = 4000; oca_model_apply(&m, &e);
    CHECK(m.thread_msgs[0].pinned == 1 && m.thread_msgs[0].pinned_by == 3);

    memset(&e, 0, sizeof e);
    e.type = OCA_EV_PIN; e.channel_id = 10; e.message_id = 77; e.op = 0;
    oca_model_apply(&m, &e);
    CHECK(m.thread_msgs[0].pinned == 0);

    oca_model_free(&m);
}

/* A GROUP DM is titled by everyone in it, the reader included (REQ-056). This
 * went untested, and the title quietly disagreed with both the member pane and
 * the participant count beside it: a three-person group read "bob, carol". */
/* A GROUP event as the net thread makes one: the group, owned by the event. */
static void apply_group(oca_model *m, uint64_t id, const char *handle, const uint64_t *mem, uint16_t n) {
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_GROUP;
    e.group = calloc(1, sizeof *e.group);
    e.group->id = id;
    snprintf(e.group->handle, sizeof e.group->handle, "%s", handle);
    snprintf(e.group->name, sizeof e.group->name, "%s", handle);
    for (uint16_t i = 0; i < n; i++) e.group->members[i] = mem[i];
    e.group->n_members = n;
    oca_model_apply(m, &e);
    free(e.group);   /* NULL once the model took it */
}

/* User groups in the client (REQ-307-309): the model keeps them and each
 * channel's; a member of a group a channel has is in it through that group;
 * @group names everyone in it, for the toast; the composer offers groups; a
 * deleted group leaves every channel; and a list forgets what it did not
 * mention. */
static void test_groups_model(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 1; e.body = strdup("alice"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob");   oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 10; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 0; e.body = strdup("vault"); e.server_time = 10;
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;

    uint64_t crew[1] = { 1 }, ops[1] = { 2 };
    apply_group(&m, 7, "crew", crew, 1);
    apply_group(&m, 8, "ops", ops, 1);
    CHECK(m.n_groups == 2 && oca_model_group_by_handle(&m, "CREW") == oca_model_group(&m, 7));

    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL_GROUPS; e.channel_id = 10; e.n_groups = 1; e.groups[0] = 7;
    oca_model_apply(&m, &e);
    /* "Only through a group" is the daemon's to say, after a member list: until
     * then the model does not know whether alice was also added directly. */
    CHECK(oca_model_via_group(&m, 10, 1) == 0);
    oca_model_chanmem_begin(&m, 10);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL_VIA_GROUP; e.channel_id = 10;
    e.ids = malloc(sizeof *e.ids); e.ids[0] = 1; e.n_ids = 1;
    oca_model_apply(&m, &e);
    free(e.ids);   /* NULL once the model took it */
    CHECK(oca_model_only_via_group(&m, 10, 1) && oca_model_via_group(&m, 10, 1) == 7);
    CHECK(!oca_model_only_via_group(&m, 10, 2) && oca_model_via_group(&m, 10, 2) == 0);
    CHECK(!oca_model_only_via_group(&m, 11, 1));   /* another channel: not known */

    oca_channel *c = oca_model_channel(&m, 10);
    CHECK(c != NULL);
    if (!c) { oca_model_free(&m); return; }
    c->notify_level = OCW_NOTIFY_MENTIONS;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 1; e.author_id = 2;
    e.server_time = 100; e.body = strdup("@ops only"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    int men = 0, kw = 0, vip = 0;
    CHECK(oca_model_notify_scan(&m, c, 0, 0, 0, &men, &kw, &vip) == NULL);   /* not alice's group */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 2; e.author_id = 2;
    e.server_time = 200; e.body = strdup("@Crew standup"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    const oca_msg *pick = oca_model_notify_scan(&m, c, 0, 0, 0, &men, &kw, &vip);
    CHECK(pick && pick->message_id == 2 && men == 1);

    oca_completion comp[8]; int start = 0, kind = 0;
    size_t nc = oca_complete(&m, "hey @cr", comp, 8, &start, &kind);
    CHECK(nc >= 1 && kind == OCA_AC_MENTION && strcmp(comp[0].repl, "@crew") == 0);

    memset(&e, 0, sizeof e);
    e.type = OCA_EV_GROUP_DELETED; e.message_id = 7;
    oca_model_apply(&m, &e);
    CHECK(oca_model_group(&m, 7) == NULL && c->n_groups == 0 && oca_model_via_group(&m, 10, 1) == 0);

    /* The total that follows a notice (REQ-308): kept for that message only. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MENTION_UNRESOLVED; e.channel_id = 10; e.message_id = 5; e.n_peers = 1; e.peers[0] = 2;
    e.body = strdup("bob"); oca_model_apply(&m, &e); free(e.body);
    uint32_t ts = m.unresolved.total_seq;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MENTION_UNRESOLVED_MORE; e.channel_id = 10; e.message_id = 4; e.count = 20;
    oca_model_apply(&m, &e);
    CHECK(m.unresolved.total == 0 && m.unresolved.total_seq == ts);   /* another message */
    e.message_id = 5;
    oca_model_apply(&m, &e);
    CHECK(m.unresolved.total == 20 && m.unresolved.total_seq == ts + 1);

    /* A list: ops was deleted while away, so a list that names only a new one
     * leaves only that one. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_GROUPS_END; oca_model_apply(&m, &e);    /* the list at sign-in: ops, seen */
    CHECK(m.n_groups == 1);
    apply_group(&m, 9, "design", crew, 1);                 /* the next list names design only */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_GROUPS_END; oca_model_apply(&m, &e);
    CHECK(m.n_groups == 1 && oca_model_group(&m, 9) != NULL && oca_model_group(&m, 8) == NULL);
    oca_model_free(&m);
}

/* A roster asked for twice before either answer came lists each member once
 * (two clears, then both answers): the second answer updates, it does not add. */
static void test_chanmem_overlap(void) {
    oca_model m; oca_model_init(&m);
    oca_model_chanmem_begin(&m, 10);
    oca_model_chanmem_begin(&m, 10);          /* opened, then refreshed */
    for (int pass = 0; pass < 2; pass++)     /* both answers arrive */
        for (uint64_t uid = 1; uid <= 2; uid++) {
            oca_ev e; memset(&e, 0, sizeof e);
            e.type = OCA_EV_CHAN_MEMBER; e.channel_id = 10; e.user_id = uid;
            e.status = (uint8_t)(pass ? OCW_ROLE_ADMIN : OCW_ROLE_MEMBER); e.server_time = 100 + (uint64_t)pass;
            oca_model_apply(&m, &e);
        }
    CHECK(m.n_chanmem == 2);
    CHECK(m.chanmem[0].user_id == 1 && m.chanmem[1].user_id == 2);
    CHECK(m.chanmem[0].role == OCW_ROLE_ADMIN && m.chanmem[0].joined_at == 101);   /* the later answer */
    oca_model_free(&m);
}

static void test_group_dm_title(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;                                  /* signed in as alice */

    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 1; e.body = strdup("alice"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob");   oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 3; e.body = strdup("carol"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;

    /* The daemon sends every member of the DM, self included (dbwriter.c selects
     * the whole channel_members row set), so n_peers is 3 here, not 2. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 20; e.status = 1; e.op = OCW_CHANNEL_KIND_DM;
    e.user_id = 2; e.server_time = 500;
    e.n_peers = 3; e.peers[0] = 1; e.peers[1] = 2; e.peers[2] = 3;
    oca_model_apply(&m, &e);

    const oca_channel *c = oca_model_channel(&m, 20);
    CHECK(c != NULL);
    CHECK(c->n_peers == 3);                          /* the count the GUI badge draws */

    char title[96];
    oca_model_dm_title(&m, c, title, sizeof title);
    {   /* every participant, alphabetical, self included */
        const char *ta = strstr(title, "alice"), *tb = ta ? strstr(ta, "bob") : NULL, *tc = tb ? strstr(tb, "carol") : NULL;
        CHECK(ta && tb && tc);
    }

    /* A 1:1 DM is still titled by the other person, not by both of them. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 21; e.status = 1; e.op = OCW_CHANNEL_KIND_DM;
    e.user_id = 2; e.server_time = 600; oca_model_apply(&m, &e);
    const oca_channel *d = oca_model_channel(&m, 21);
    CHECK(d != NULL);
    oca_model_dm_title(&m, d, title, sizeof title);
    CHECK(strcmp(title, "bob") == 0);

    oca_model_free(&m);
}

/* Out of office (REQ-122): in force from its start to just before its end,
 * decided from the times, so it ends with nothing sent; and the composer's
 * notice names the other person of a DM, or someone mentioned, while it holds. */
static void ooo_user(oca_model *m, uint64_t uid, const char *name, uint64_t start, uint64_t end, const char *msg) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = uid; e.body = strdup(name);
    e.ooo_start = start; e.ooo_end = end;
    snprintf(e.ooo_message, sizeof e.ooo_message, "%s", msg);
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body);
}

static void test_out_of_office(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    ooo_user(&m, 1, "alice", 1000, 9000, "me, away");
    ooo_user(&m, 2, "bob", 1000, 5000, "Back Monday");
    ooo_user(&m, 3, "carol", 0, 0, "");

    /* The boundaries: start counts, end does not. */
    CHECK(oca_model_ooo_active(&m, 2, 999) == NULL);
    CHECK(oca_model_ooo_active(&m, 2, 1000) != NULL);
    CHECK(oca_model_ooo_active(&m, 2, 4999) != NULL);
    CHECK(oca_model_ooo_active(&m, 2, 5000) == NULL);
    CHECK(oca_model_ooo_active(&m, 3, 2000) == NULL);   /* none set */
    CHECK(oca_model_ooo_active(&m, 99, 2000) == NULL);  /* nobody */
    {
        const oca_member *b = oca_model_ooo_active(&m, 2, 2000);
        CHECK(b && strcmp(b->ooo_message, "Back Monday") == 0);
        char lbl[96];
        oca_model_ooo_label(b, lbl, sizeof lbl);
        /* contract: the plan's own words, which both frontends show and cut at "until " */
        CHECK(strncmp(lbl, "Out of office until ", 20) == 0);
    }

    /* A DM with bob, a DM with carol, and a channel. */
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 30; e.status = 1; e.op = OCW_CHANNEL_KIND_DM; e.user_id = 2;
    oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 31; e.status = 1; e.op = OCW_CHANNEL_KIND_DM; e.user_id = 3;
    oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 32; e.status = 1; e.op = OCW_CHANNEL_KIND; e.is_public = 1;
    e.body = strdup("general");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    free(e.body);

    /* Writing to bob in your DM: said while he is away, not after. */
    const oca_member *u = oca_model_ooo_for_compose(&m, 30, "", 2000);
    CHECK(u && u->user_id == 2);
    CHECK(oca_model_ooo_for_compose(&m, 30, "", 5000) == NULL);
    /* Carol is in; a channel with no mention says nothing. */
    CHECK(oca_model_ooo_for_compose(&m, 31, "hello", 2000) == NULL);
    CHECK(oca_model_ooo_for_compose(&m, 32, "hello all", 2000) == NULL);
    /* Mentioning bob, by name in any case or by id, anywhere. */
    u = oca_model_ooo_for_compose(&m, 32, "can @Bob look at this", 2000);
    CHECK(u && u->user_id == 2);
    u = oca_model_ooo_for_compose(&m, 31, "ask <@U2> about it", 2000);
    CHECK(u && u->user_id == 2);
    /* Not a broadcast, not someone in, and never me. */
    CHECK(oca_model_ooo_for_compose(&m, 32, "@here @carol", 2000) == NULL);
    CHECK(oca_model_ooo_for_compose(&m, 32, "@alice note to self", 2000) == NULL);
    /* An address is not a mention. */
    CHECK(oca_model_ooo_for_compose(&m, 32, "mail bob@example.com", 2000) == NULL);

    /* Cleared by a later row with no end. */
    ooo_user(&m, 2, "bob", 0, 0, "");
    CHECK(oca_model_ooo_active(&m, 2, 2000) == NULL);
    CHECK(oca_model_ooo_for_compose(&m, 30, "", 2000) == NULL);
    oca_model_free(&m);
}

/* A channel that appears AFTER the settings sync starts at the user's global
 * default (REQ-134), not at whatever zeroed memory means.
 *
 * NOTIFY_PREFS is a full sync: its header sets the default and re-seeds every
 * channel the model already holds, then the per-channel entries set the
 * exceptions. A channel created later never passed through that, so it was born
 * with notify_level 0 — which is OCW_NOTIFY_ALL, the one level a user who set
 * "only when mentioned" has explicitly said they do not want. The setting held
 * until somebody made a channel and then quietly stopped holding there. */
static void test_new_channel_takes_the_default_level(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;

    oca_ev e;
    /* The sync: "mentions only, everywhere". */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_DND; e.op = OCW_NOTIFY_MENTIONS; oca_model_apply(&m, &e);
    CHECK(m.notify_default == OCW_NOTIFY_MENTIONS);

    /* A channel that arrives afterwards. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 42; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 1; e.body = strdup("late"); e.server_time = 500;
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;

    const oca_channel *c = oca_model_channel(&m, 42);
    CHECK(c != NULL);
    if (c) CHECK(c->notify_level == OCW_NOTIFY_MENTIONS);

    /* An explicit per-channel preference still outranks the default, so this
     * is a floor and not a new way to ignore what the user set. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_NOTIFY_PREF; e.channel_id = 42; e.op = OCW_NOTIFY_ALL; e.status = 0;
    oca_model_apply(&m, &e);
    c = oca_model_channel(&m, 42);
    if (c) CHECK(c->notify_level == OCW_NOTIFY_ALL);

    /* And a default of ALL still means ALL: the seeding must not have been
     * written as "anything but zero". */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_DND; e.op = OCW_NOTIFY_ALL; oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 43; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 1; e.body = strdup("later"); e.server_time = 600;
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    c = oca_model_channel(&m, 43);
    CHECK(c != NULL);
    if (c) CHECK(c->notify_level == OCW_NOTIFY_ALL);

    oca_model_free(&m);
}

/* Every CHANNEL_INFO for a channel moves its info_seq, and one for another
 * channel does not: an invite or a removal is answered with nothing else, so it
 * is what an open roster watches to know it should ask again. */
/* The daemon's critical failures in the model (REQ-263): nothing until a summary
 * says this is an owner or admin; the counts; a list that replaces the last;
 * and a new session that starts from nothing again. */
/* In-app feedback (feedback.h): each kind's lifetime, a repeat refreshing
 * rather than stacking, what goes when full, holding, progress ending as a
 * result, and banners by severity -- with what was said, and how loudly. */
static char g_fb_said[8][OCP_FB_TEXT];
static int  g_fb_loud[8], g_fb_n_said;
static void fb_say(const char *text, int assertive) {
    if (g_fb_n_said < 8) { snprintf(g_fb_said[g_fb_n_said], OCP_FB_TEXT, "%s", text); g_fb_loud[g_fb_n_said++] = assertive; }
}
static void test_feedback(void) {
    ocp_fb f; ocp_fb_init(&f, fb_say);
    uint64_t t = 1000;
    uint32_t a = ocp_fb_show(&f, OCP_FB_CONFIRM, T_SAID, NULL, 0, t);
    CHECK(a && f.n == 1 && f.t[0].deadline_ms == t + 4000);
    CHECK(g_fb_n_said == 1 && !g_fb_loud[0] && !strcmp(g_fb_said[0], T_SAID));
    CHECK(ocp_fb_show(&f, OCP_FB_CONFIRM, T_SAID, NULL, 0, t + 3000) == a && f.n == 1);   /* again: refreshed */
    CHECK(f.t[0].deadline_ms == t + 7000 && g_fb_n_said == 2);
    CHECK(ocp_fb_duration_ms(OCP_FB_CONFIRM, "a sentence that runs well past forty characters, as some do") > 4000);
    CHECK(ocp_fb_duration_ms(OCP_FB_CONFIRM, "x") == 4000 && ocp_fb_duration_ms(OCP_FB_UNDO, "x") == 10000);
    CHECK(ocp_fb_duration_ms(OCP_FB_FAILED, "x") == 0 && ocp_fb_duration_ms(OCP_FB_PROGRESS, "x") == 0);
    CHECK(ocp_fb_duration_ms(OCP_FB_NOTICE, "x") == 0);   /* a notice stays until acted on */
    {
        ocp_fb g; ocp_fb_init(&g, NULL);
        uint32_t nt = ocp_fb_show(&g, OCP_FB_NOTICE, "Your summary of #kudos (Today) is ready", "View", 1000, t);
        ocp_fb_tick(&g, t + 3600000);
        CHECK(ocp_fb_find(&g, nt) != NULL);                   /* an hour on, still there */
        ocp_fb_dismiss(&g, nt);
        CHECK(ocp_fb_find(&g, nt) == NULL);
    }
    uint32_t fail = ocp_fb_show(&f, OCP_FB_FAILED, "Screen sharing could not start.", NULL, 0, t);
    CHECK(g_fb_loud[2] == 1);                                                     /* a failure, said assertively */
    uint32_t prog = ocp_fb_show(&f, OCP_FB_PROGRESS, "Sending video message…", NULL, 0, t);
    CHECK(f.n == 3);
    /* Full: a fourth sends the confirmation away, never the failure or progress. */
    uint32_t und = ocp_fb_show(&f, OCP_FB_UNDO, "Draft deleted", "Undo", 7, t);
    CHECK(f.n == 3 && !ocp_fb_find(&f, a) && ocp_fb_find(&f, fail) && ocp_fb_find(&f, prog) && ocp_fb_find(&f, und));
    CHECK(!strcmp(ocp_fb_find(&f, und)->action, "Undo") && ocp_fb_find(&f, und)->action_id == 7);
    /* Time passes: failures and progress stay; Undo held while pointed at. */
    ocp_fb_hold(&f, und, t + 9000);
    CHECK(!ocp_fb_tick(&f, t + 60000) && ocp_fb_find(&f, und));
    ocp_fb_hold(&f, 0, t + 60000);                                                  /* the pointer leaves: 2 s more */
    CHECK(!ocp_fb_tick(&f, t + 61000) && ocp_fb_tick(&f, t + 62500) && !ocp_fb_find(&f, und));
    CHECK(ocp_fb_find(&f, fail) && ocp_fb_find(&f, prog));
    /* Progress ends as a confirmation, which then leaves by itself. */
    CHECK(ocp_fb_update(&f, prog, OCP_FB_CONFIRM, "Video message sent", t + 70000));
    CHECK(ocp_fb_tick(&f, t + 74100) && !ocp_fb_find(&f, prog) && ocp_fb_find(&f, fail));
    ocp_fb_dismiss(&f, fail);
    CHECK(f.n == 0 && !ocp_fb_update(&f, prog, OCP_FB_CONFIRM, "x", t));
    /* Banners: the most severe shows; a repeat of the same state is not said again. */
    int said = g_fb_n_said;
    ocp_fb_banner_set(&f, 1, OCP_FB_ERROR, "Connection lost: reconnecting in 3s…", "Retry now", 9);
    ocp_fb_banner_set(&f, 2, OCP_FB_INFO, "This channel is archived.", NULL, 0);
    CHECK(ocp_fb_banner_top(&f) && ocp_fb_banner_top(&f)->id == 1 && g_fb_n_said == said + 2 && g_fb_loud[said]);
    ocp_fb_banner_set(&f, 1, OCP_FB_ERROR, "Connection lost: reconnecting in 2s…", "Retry now", 9);
    CHECK(g_fb_n_said == said + 2 && strstr(ocp_fb_banner_top(&f)->text, "2s"));
    ocp_fb_banner_clear(&f, 1);
    CHECK(ocp_fb_banner_top(&f) && ocp_fb_banner_top(&f)->id == 2);
    ocp_fb_banner_set(&f, 2, OCP_FB_INFO, "", NULL, 0);                            /* empty: cleared */
    CHECK(ocp_fb_banner_top(&f) == NULL);
}

/* Where the platform's own notifications are not built (osnotify.none.c):
 * nothing can be raised or taken back, and every call says so, so the frontend
 * falls back and the badges carry on. */
static void test_osnotify_null(void) {
    CHECK(ocp_osn_init("test.app", "Test", NULL, 0, NULL) == 0);
    CHECK(ocp_osn_available() == 0 && ocp_osn_caps() == 0);
    const char *labels[1] = { "Send" }, *args[1] = { "reply|0|1|" };
    ocp_osn n = { "bob", "hello", "#general", "c1", "w0", "openchime://x/c/1", OCP_OSN_SOUND_IM, "Reply",
                 labels, args, 1 };
    CHECK(ocp_osn_show(&n) == OCP_OSN_NOT_SHOWN);
    CHECK(ocp_osn_withdraw("c1", "w0") == 0 && ocp_osn_withdraw_group("w0") == 0);
    ocp_osn_done();
}

/* A tombstone taken back (REQ-052): the body returns in place. */
static void test_restore_model(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 70; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.body = strdup("room");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 70; e.message_id = 5; e.author_id = 2;
    e.body = strdup(T_KEPT);
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_DELETE; e.channel_id = 70; e.message_id = 5;
    oca_model_apply(&m, &e);
    const oca_channel *c = oca_model_channel(&m, 70);
    CHECK(c && c->n_msgs == 1 && c->msgs[0].deleted);
    memset(&e, 0, sizeof e); e.type = OCA_EV_RESTORE; e.channel_id = 70; e.message_id = 5;
    e.body = strdup(T_KEPT);
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    free(e.body);
    c = oca_model_channel(&m, 70);
    CHECK(c && c->n_msgs == 1 && !c->msgs[0].deleted && c->msgs[0].body && !strcmp(c->msgs[0].body, T_KEPT));
    oca_model_free(&m);
}

/* A poll folded into the model (REQ-225): the daemon's definition and tallies
 * on the message, the user's own selection kept when a tally for everyone
 * arrives without it, the poll gone with a tombstone, and the who-voted rows
 * kept for the poll asked about only. */
static oca_poll_view *poll_ev(uint8_t flags, uint16_t mine, uint32_t c0, uint32_t c1) {
    oca_poll_view *pv = calloc(1, sizeof *pv);
    if (!pv) return NULL;
    pv->flags = flags; pv->mine = mine; pv->n_options = 2;
    snprintf(pv->labels[0], sizeof pv->labels[0], "%s", "red");
    snprintf(pv->labels[1], sizeof pv->labels[1], "%s", "blue");
    pv->counts[0] = c0; pv->counts[1] = c1; pv->voters = c0 + c1;
    return pv;
}

/* A table reads as one line wherever a message is summed up (MARKDOWN.md §1a):
 * the sidebar's preview and the one-line text a toast or a screen reader gets. */
static void test_table_preview(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 73; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.body = strdup("room");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 73; e.message_id = 4; e.author_id = 2;
    e.body = strdup("| a | b |\n|---|---|\n| 1 | 2 |");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    const oca_channel *c = oca_model_channel(&m, 73);
    /* contract: the excerpt wording MARKDOWN.md §1a specifies */
    CHECK(c && strcmp(c->preview, "Table: 1 row \xC3\x97 2 columns") == 0);
    char line[128];
    oca_model_msg_preview(&m, c ? &c->msgs[0] : NULL, line, sizeof line);
    /* contract: the same wording */
    CHECK(strcmp(line, "Table: 1 row \xC3\x97 2 columns") == 0);
    oca_model_free(&m);
}

/* A draft written while signed out survives the list a sign-in brings (the
 * server has not had it yet); the next list decides. One written while signed
 * in is the server's to drop. */
static void test_offline_draft(void) {
    oca_model m; oca_model_init(&m);
    m.authed = 0;
    oca_model_draft_local(&m, 5, 0, "typed while away");
    m.authed = 1;
    oca_model_draft_local(&m, 6, 0, "typed while here");
    oca_ev e;
    oca_model_drafts_begin(&m);
    memset(&e, 0, sizeof e); e.type = OCA_EV_DRAFTS_END;
    oca_model_apply(&m, &e);
    CHECK(oca_model_draft(&m, 5, 0) && !strcmp(oca_model_draft(&m, 5, 0), "typed while away"));
    CHECK(!oca_model_draft(&m, 6, 0) || !oca_model_draft(&m, 6, 0)[0]);
    oca_model_drafts_begin(&m);
    oca_model_apply(&m, &e);
    CHECK(!oca_model_draft(&m, 5, 0) || !oca_model_draft(&m, 5, 0)[0]);
    oca_model_free(&m);
}

/* Getting back into a call (PROTOCOL.md §5.17): the next try's time is kept
 * while it waits, and cleared once back in; a rejoin that turned the camera
 * back on bumps the sequence the frontend starts it again on, and one that did
 * not leaves it. */
static void test_call_camera_resume(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    oca_call_view *v = calloc(1, sizeof *v);
    v->call_id = 77; v->n_parts = 1; v->parts[0] = 1;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CALL_JOINED; e.call_id = 77; e.call = v;
    oca_model_apply(&m, &e);
    CHECK(m.in_call && m.call_cam_seq == 0);
    memset(&e, 0, sizeof e); e.type = OCA_EV_CALL_REJOINING; e.call_id = 77; e.server_time = 0;
    oca_model_apply(&m, &e);
    CHECK(!m.in_call && m.call_rejoining == 77 && m.call_rejoin_next_ms == 0);
    e.server_time = 123456;
    oca_model_apply(&m, &e);
    CHECK(m.call_rejoining == 77 && m.call_rejoin_next_ms == 123456);
    memset(&e, 0, sizeof e); e.type = OCA_EV_CALL_JOINED; e.call_id = 77; e.call = v; e.op = 1;
    oca_model_apply(&m, &e);
    CHECK(m.in_call && !m.call_rejoining && m.call_rejoin_next_ms == 0 && m.call_back_seq == 1 && m.call_cam_seq == 1);
    memset(&e, 0, sizeof e); e.type = OCA_EV_CALL_REJOINING; e.call_id = 77;
    oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e); e.type = OCA_EV_CALL_JOINED; e.call_id = 77; e.call = v; e.op = 0;
    oca_model_apply(&m, &e);
    CHECK(m.in_call && m.call_back_seq == 2 && m.call_cam_seq == 1);
    free(v);
    oca_model_free(&m);
}

/* The safety words of an encrypted DM (PRIVATE-DM.md §5): seven words of the EFF
 * list, the same from either end, different when a key or an id differs, and
 * for fixed inputs the sequence a second implementation of the derivation gave,
 * so it cannot drift. */
static int on_list(const char *w, size_t n) {
    for (int i = 0; i < OCA_EFF_WORDS; i++)
        if (strlen(oca_eff_words[i]) == n && !memcmp(oca_eff_words[i], w, n)) return 1;
    return 0;
}
static void test_pdm_safety_words(void) {
    uint8_t k1[32], k2[32], k3[32];
    memset(k1, 0x11, 32); memset(k2, 0x22, 32); memset(k3, 0x23, 32);
    char a[OCA_PDM_SAFETY_LEN], b[OCA_PDM_SAFETY_LEN], c[OCA_PDM_SAFETY_LEN], d[OCA_PDM_SAFETY_LEN];
    oca_pdm_safety_words(7, k1, 9, k2, a);
    oca_pdm_safety_words(9, k2, 7, k1, b);
    CHECK(!strcmp(a, b));
    CHECK(!strcmp(a, "lurk brought snaking presuming recolor gallantly steering"));
    int words = 0;
    for (const char *p = a; *p; ) {
        const char *e = strchr(p, ' ');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        CHECK(on_list(p, n));
        words++;
        p += n + (e ? 1 : 0);
    }
    CHECK(words == OCA_PDM_SAFETY_WORDS);
    oca_pdm_safety_words(7, k1, 9, k3, c);      /* the other key differs */
    oca_pdm_safety_words(7, k1, 10, k2, d);     /* the other id differs */
    CHECK(strcmp(a, c) != 0 && strcmp(a, d) != 0);
}

/* Named drafts (REQ-223) are kept by id beside the composer's draft: one
 * arriving does not overwrite the composer's, the composer's does not
 * overwrite them, they list newest first, an empty body removes one, and a
 * list that no longer mentions one drops it. */
static void named_ev(oca_model *m, uint64_t id, uint64_t cid, uint64_t at, const char *name, const char *body) {
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_DRAFT; e.channel_id = cid; e.server_time = at;
    e.body = (char *)body; e.draft_id = id; e.draft_name = (char *)name;
    oca_model_apply(m, &e);
}
static void test_named_drafts(void) {
    oca_model m; oca_model_init(&m);
    m.authed = 1;
    oca_model_draft_local(&m, 5, 0, "in the box");
    named_ev(&m, 41, 5, 100, "plan", "set aside");
    named_ev(&m, 42, 5, 200, "later", "for later");
    named_ev(&m, 43, 6, 300, "elsewhere", "other room");
    CHECK(oca_model_draft(&m, 5, 0) && !strcmp(oca_model_draft(&m, 5, 0), "in the box"));
    const oca_draft_view *l[10];
    CHECK(oca_model_named_drafts(&m, 5, l, 10) == 2);
    CHECK(l[0]->id == 42 && !strcmp(l[0]->name, "later") && l[1]->id == 41 && !strcmp(l[1]->body, "set aside"));
    oca_model_draft_local(&m, 5, 0, "changed in the box");
    CHECK(oca_model_named_drafts(&m, 5, l, 10) == 2 && !strcmp(l[1]->body, "set aside"));
    named_ev(&m, 41, 5, 400, "plan", "set aside again");    /* replaced by id */
    CHECK(oca_model_named_drafts(&m, 5, l, 10) == 2 && l[0]->id == 41 && !strcmp(l[0]->body, "set aside again"));
    named_ev(&m, 42, 5, 500, "later", "");                  /* deleted by id */
    CHECK(oca_model_named_drafts(&m, 5, l, 10) == 1 && l[0]->id == 41);
    CHECK(oca_model_draft(&m, 5, 0) && !strcmp(oca_model_draft(&m, 5, 0), "changed in the box"));
    /* A list that names only 43 drops 41; the composer's was written signed in, so it goes too. */
    oca_model_drafts_begin(&m);
    named_ev(&m, 43, 6, 300, "elsewhere", "other room");
    oca_ev e; memset(&e, 0, sizeof e); e.type = OCA_EV_DRAFTS_END;
    oca_model_apply(&m, &e);
    CHECK(oca_model_named_drafts(&m, 5, l, 10) == 0 && oca_model_named_drafts(&m, 6, l, 10) == 1);
    CHECK(!oca_model_has_draft(&m, 6));                     /* a named one is not the composer's */
    oca_model_free(&m);
}

/* Out of a private channel: what was loaded goes and it is forgotten (out of
 * the lists); added again, it is back. A public one left stays readable. */
static void test_private_left(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    for (int k = 0; k < 2; k++) {
        memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 80 + (uint64_t)k; e.status = 1; e.op = OCW_CHANNEL_KIND;
        e.is_public = (uint8_t)k; e.body = strdup(k ? "open" : "closed");
        oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 80 + (uint64_t)k; e.message_id = 10 + (uint64_t)k; e.author_id = 2;
        e.server_time = 1000; e.body = strdup("said in it");
        oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 80 + (uint64_t)k; e.status = 0; e.op = OCW_CHANNEL_KIND;
        e.is_public = (uint8_t)k; e.body = strdup(k ? "open" : "closed");
        oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    }
    const oca_channel *priv = oca_model_channel(&m, 80), *pub = oca_model_channel(&m, 81);
    CHECK(priv && priv->forgotten && priv->n_msgs == 0);
    CHECK(pub && !pub->forgotten && pub->n_msgs == 1);
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 80; e.status = 1; e.op = OCW_CHANNEL_KIND; e.body = strdup("closed");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    priv = oca_model_channel(&m, 80);
    CHECK(priv && !priv->forgotten);
    oca_model_free(&m);
}

/* A conversation's time follows what arrives, so the lists order by it and
 * show it; an older message (a backfill) never moves it back. An encrypted
 * DM's list row shows no line of what was said in it. */
static void test_list_time_live(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 74; e.status = 1; e.op = OCW_CHANNEL_KIND_DM;
    e.body = strdup("");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 75; e.status = 1; e.op = OCW_CHANNEL_KIND_DM; e.e2e = 1;
    e.body = strdup("");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    uint64_t at[3] = { 5000, 3000, 7000 };
    for (int i = 0; i < 3; i++) {
        memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 74; e.message_id = (uint64_t)(10 + i); e.author_id = 2;
        e.server_time = at[i]; e.body = strdup("said");
        oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        const oca_channel *c = oca_model_channel(&m, 74);
        CHECK(c && c->last_message_at == (i == 2 ? 7000u : 5000u));
    }
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 75; e.message_id = 20; e.author_id = 2;
    e.server_time = 8000; e.body = strdup("sealed words");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    const oca_channel *c = oca_model_channel(&m, 75);
    CHECK(c && c->preview[0] == 0 && c->last_message_at == 8000 && c->n_msgs == 1);
    oca_model_free(&m);
}

/* The Threads view keeps the server's order, newest activity first, however its
 * threads arrive: one told of live goes to its place, and a list again re-sorts. */
static void test_threads_order(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    uint64_t at[3] = { 1000, 3000, 2000 };
    for (int i = 0; i < 3; i++) {
        memset(&e, 0, sizeof e); e.type = OCA_EV_THREAD_SUMMARY; e.channel_id = 1; e.message_id = (uint64_t)(10 + i);
        e.following = 1; e.pinned_at = at[i]; e.body = strdup("t");
        oca_model_apply(&m, &e); free(e.body);
    }
    CHECK(m.n_threads == 3 && m.threads[0].root_id == 11 && m.threads[1].root_id == 12 && m.threads[2].root_id == 10);
    /* The oldest gets a new reply: first. */
    memset(&e, 0, sizeof e); e.type = OCA_EV_THREAD_SUMMARY; e.channel_id = 1; e.message_id = 10; e.following = 1; e.pinned_at = 4000; e.body = strdup("t");
    oca_model_apply(&m, &e); free(e.body);
    CHECK(m.threads[0].root_id == 10 && m.threads[1].root_id == 11);
    oca_model_free(&m);
}

/* A move done (MESSAGE_MOVED): the model names the message and counts it, so
 * the app says "Moved to" only once the server has moved it. */
static void test_moved_told(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 76; e.status = 1; e.body = strdup("");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 76; e.message_id = 30; e.author_id = 2;
    e.server_time = 1000; e.body = strdup("moving");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    uint32_t before = m.moved_seq;
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE_MOVED; e.channel_id = 76; e.message_id = 30; e.to_channel = 77;
    oca_model_apply(&m, &e);
    const oca_channel *c = oca_model_channel(&m, 76);
    CHECK(m.moved_seq == before + 1 && m.moved_mid == 30 && c && c->n_msgs == 0);
    oca_model_free(&m);
}

/* The workspace's settings (WORKSPACE_SETTINGS): held as told, read by key,
 * replaced whole by the next. */
static void test_workspace_settings_model(void) {
    oca_model m; oca_model_init(&m);
    char v[64];
    CHECK(oca_model_workspace_setting(&m, "default_channels", v, sizeof v) == 0 && v[0] == '\0');
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_WORKSPACE_SETTINGS;
    e.body = strdup("workspace_name\x1f" "Acme\x1e" "default_channels\x1f" "announcements,help\x1e");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(oca_model_workspace_setting(&m, "workspace_name", v, sizeof v) == 1 && !strcmp(v, "Acme"));
    CHECK(oca_model_workspace_setting(&m, "default_channels", v, sizeof v) == 1 && !strcmp(v, "announcements,help"));
    CHECK(oca_model_workspace_setting(&m, "default", v, sizeof v) == 0);   /* a prefix is not a key */
    memset(&e, 0, sizeof e); e.type = OCA_EV_WORKSPACE_SETTINGS;
    e.body = strdup("workspace_name\x1f\x1e");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(oca_model_workspace_setting(&m, "workspace_name", v, sizeof v) == 1 && v[0] == '\0');
    CHECK(oca_model_workspace_setting(&m, "default_channels", v, sizeof v) == 0);
    /* Who may add custom emoji: everyone unless told otherwise; with
     * `admins`, a member may not and an admin may. */
    CHECK(oca_model_may_add_emoji(&m) == 1);
    m.user_id = 7;
    m.users = calloc(1, sizeof *m.users);
    m.n_users = 1;
    if (m.users) { m.users[0].user_id = 7; m.users[0].role = OCW_ROLE_MEMBER; }
    memset(&e, 0, sizeof e); e.type = OCA_EV_WORKSPACE_SETTINGS;
    e.body = strdup("custom_emoji_add\x1f" "admins\x1e");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(oca_model_may_add_emoji(&m) == 0);
    if (m.users) m.users[0].role = OCW_ROLE_ADMIN;
    CHECK(oca_model_may_add_emoji(&m) == 1);
    oca_model_free(&m);
}

/* The edit and delete windows as the client reads them (REQ-051/052). */
static void test_change_windows_model(void) {
    oca_model m; oca_model_init(&m);
    const uint64_t sent = 1000000;
    CHECK(oca_model_may_change_own(&m, sent, 1, sent + 400ull * 86400000) == 1);   /* not told: always */
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_WORKSPACE_SETTINGS;
    e.body = strdup("edit_window\x1f" "60\x1e" "delete_window\x1f" "never\x1e");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(oca_model_may_change_own(&m, sent, 1, sent + 59000) == 1);
    CHECK(oca_model_may_change_own(&m, sent, 1, sent + 61000) == 0);
    CHECK(oca_model_may_change_own(&m, sent, 1, sent - 5000) == 1);   /* a clock behind the server's */
    CHECK(oca_model_may_change_own(&m, sent, 0, sent) == 0);
    memset(&e, 0, sizeof e); e.type = OCA_EV_WORKSPACE_SETTINGS;
    e.body = strdup("edit_window\x1f\x1e");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(oca_model_may_change_own(&m, sent, 1, sent + 61000) == 1);
    CHECK(oca_model_may_change_own(&m, sent, 0, sent + 61000) == 1);
    oca_model_free(&m);
}

/* What a broadcast mention will do, as the composer reads it (REQ-221). */
static void bc_settings(oca_model *m, const char *body) {
    oca_ev e; memset(&e, 0, sizeof e); e.type = OCA_EV_WORKSPACE_SETTINGS; e.body = strdup(body);
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
}
static void bc_me(oca_model *m, uint8_t role) {
    oca_ev e; memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 1; e.status = role;
    e.body = strdup("me"); oca_model_apply(m, &e); free(e.body); e.body = NULL;
}
static void test_broadcast_model(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    bc_me(&m, OCW_ROLE_MEMBER);
    oca_model_chanmem_begin(&m, 10);
    for (uint64_t uid = 1; uid <= 5; uid++) {
        oca_ev e; memset(&e, 0, sizeof e);
        e.type = OCA_EV_CHAN_MEMBER; e.channel_id = 10; e.user_id = uid;
        oca_model_apply(&m, &e);
    }
    m.chanmem_loading = 0;
    char tok[24]; size_t n = 0;

    CHECK(oca_model_broadcast_will_notify(&m, 10, "hello @bob", tok, sizeof tok, &n) == -1);
    CHECK(oca_model_broadcast_will_notify(&m, 10, "@channel standup", tok, sizeof tok, &n) == 1);   /* not told */
    CHECK(!strcmp(tok, "@channel") && n == 5);

    bc_settings(&m, "broadcast_mentions\x1f" "admins\x1e" "broadcast_large\x1f" "0\x1e");
    CHECK(oca_model_broadcast_will_notify(&m, 10, "ok @here", tok, sizeof tok, &n) == 0);
    CHECK(!strcmp(tok, "@here"));
    bc_me(&m, OCW_ROLE_ADMIN);
    CHECK(oca_model_broadcast_will_notify(&m, 10, "ok @here", tok, sizeof tok, &n) == 1);   /* 0: no threshold to confirm */

    bc_settings(&m, "broadcast_mentions\x1f" "admins\x1e" "broadcast_large\x1f" "5\x1e");
    CHECK(oca_model_broadcast_will_notify(&m, 10, "@everyone", tok, sizeof tok, &n) == 2);   /* at the threshold */
    bc_me(&m, OCW_ROLE_MEMBER);
    CHECK(oca_model_broadcast_will_notify(&m, 10, "@everyone", tok, sizeof tok, &n) == 0);
    bc_settings(&m, "broadcast_mentions\x1f" "admins\x1e" "broadcast_large\x1f" "6\x1e");
    CHECK(oca_model_broadcast_will_notify(&m, 10, "@everyone", tok, sizeof tok, &n) == 1);   /* under it */
    /* Another channel's size is not known, nor is this one's while its list
     * is loading: no guess, the composer asks for the list. */
    CHECK(oca_model_broadcast_will_notify(&m, 11, "@everyone", tok, sizeof tok, &n) == 3 && n == 0);
    m.chanmem_loading = 1;
    CHECK(oca_model_broadcast_will_notify(&m, 10, "@everyone", tok, sizeof tok, &n) == 3 && n == 0);
    m.chanmem_loading = 0;

    bc_settings(&m, "broadcast_mentions\x1f" "nobody\x1e" "broadcast_large\x1f" "0\x1e");
    bc_me(&m, OCW_ROLE_OWNER);
    CHECK(oca_model_broadcast_will_notify(&m, 10, "@channel", tok, sizeof tok, &n) == 0);
    /* With no threshold every channel is large: answered without a list. */
    CHECK(oca_model_broadcast_will_notify(&m, 11, "@channel", tok, sizeof tok, &n) == 0);
    oca_model_free(&m);
}

/* A channel of more than the member list's cap (OCW_MAX_MEMBER_LIST): the
 * list stops at the cap, so the confirmation names no number -- the cap's
 * would not be the channel's -- and says it notifies everyone here. */
static void test_broadcast_at_cap(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    bc_me(&m, OCW_ROLE_ADMIN);
    oca_model_chanmem_begin(&m, 10);
    for (uint64_t uid = 1; uid <= OCW_MAX_MEMBER_LIST; uid++) {
        oca_ev e; memset(&e, 0, sizeof e);
        e.type = OCA_EV_CHAN_MEMBER; e.channel_id = 10; e.user_id = uid;
        oca_model_apply(&m, &e);
    }
    m.chanmem_loading = 0;
    CHECK(m.n_chanmem == OCW_MAX_MEMBER_LIST);
    bc_settings(&m, "broadcast_mentions\x1f" "everyone\x1e" "broadcast_large\x1f" "500\x1e");
    char tok[24], whom[48]; size_t n = 99;
    CHECK(oca_model_broadcast_will_notify(&m, 10, "@channel now", tok, sizeof tok, &n) == 2);
    CHECK(n == 0);
    oca_model_broadcast_whom(n, whom, sizeof whom);
    CHECK(!strcmp(whom, "everyone here"));   /* contract: REQ-221 names no number past the list's cap */
    CHECK(!strpbrk(whom, "0123456789"));
    /* One under the cap is a count, and named. */
    m.n_chanmem = OCW_MAX_MEMBER_LIST - 1;
    bc_settings(&m, "broadcast_mentions\x1f" "everyone\x1e" "broadcast_large\x1f" "499\x1e");
    CHECK(oca_model_broadcast_will_notify(&m, 10, "@channel now", tok, sizeof tok, &n) == 2);
    oca_model_broadcast_whom(n, whom, sizeof whom);
    CHECK(n == OCW_MAX_MEMBER_LIST - 1 && !strcmp(whom, "499 people"));   /* contract: REQ-221 names how many */
    oca_model_free(&m);
}

/* The one judgement every send path makes (oca_model_broadcast_check,
 * REQ-221): the composer, Send later, the New message pane and a reply from a
 * notification each send what it answers, to a channel that may not be the
 * one whose member list is loaded. Its answer comes only from the target
 * channel's own list: another channel's, or one still loading, is asked for. */
static void bc_fill(oca_model *m, uint64_t cid, uint64_t count) {
    oca_model_chanmem_begin(m, cid);
    for (uint64_t uid = 1; uid <= count; uid++) {
        oca_ev e; memset(&e, 0, sizeof e);
        e.type = OCA_EV_CHAN_MEMBER; e.channel_id = cid; e.user_id = uid;
        oca_model_apply(m, &e);
    }
    m->chanmem_loading = 0;
}
static void test_broadcast_check(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    bc_me(&m, OCW_ROLE_MEMBER);
    bc_settings(&m, "broadcast_mentions\x1f" "admins\x1e" "broadcast_large\x1f" "5\x1e");
    bc_fill(&m, 10, 5);
    oca_bc_check v;

    oca_model_broadcast_check(&m, 10, "hello @me", &v);
    CHECK(v.act == OCA_BC_SEND && !v.note[0]);
    /* Another channel than the loaded one: its list is asked for. */
    oca_model_broadcast_check(&m, 11, "@here quick one", &v);
    CHECK(v.act == OCA_BC_LOAD && !strcmp(v.token, "@here"));
    CHECK(v.note[0] && strstr(v.note, v.token));
    /* The target's own list, still loading: the same. */
    m.chanmem_loading = 1;
    oca_model_broadcast_check(&m, 10, "@here quick one", &v);
    CHECK(v.act == OCA_BC_LOAD);
    m.chanmem_loading = 0;
    /* At the threshold, from a member: notifies nobody, said and sent. */
    oca_model_broadcast_check(&m, 10, "@everyone lunch", &v);
    CHECK(v.act == OCA_BC_NOTE && !strcmp(v.token, "@everyone"));
    CHECK(v.note[0] && strstr(v.note, v.token) && !v.title[0]);
    /* From an admin: asks first, naming how many. */
    bc_me(&m, OCW_ROLE_ADMIN);
    oca_model_broadcast_check(&m, 10, "@everyone lunch", &v);
    CHECK(v.act == OCA_BC_CONFIRM && strtol(v.whom, NULL, 10) == 5);
    CHECK(strstr(v.title, v.whom) && strstr(v.why, v.token) && !v.note[0]);
    /* Under the threshold: sent, nothing said. */
    bc_settings(&m, "broadcast_mentions\x1f" "admins\x1e" "broadcast_large\x1f" "6\x1e");
    oca_model_broadcast_check(&m, 10, "@channel lunch", &v);
    CHECK(v.act == OCA_BC_SEND && !v.note[0] && !v.title[0]);

    /* The list that comes in is the target's, and the one it replaced is no
     * longer known: the answers swap. */
    bc_fill(&m, 11, 7);
    oca_model_broadcast_check(&m, 11, "@here quick one", &v);
    CHECK(v.act == OCA_BC_CONFIRM && strtol(v.whom, NULL, 10) == 7);
    oca_model_broadcast_check(&m, 10, "@here quick one", &v);
    CHECK(v.act == OCA_BC_LOAD);

    /* At the list's cap: the channel may be larger, so no number. */
    bc_settings(&m, "broadcast_mentions\x1f" "everyone\x1e" "broadcast_large\x1f" "500\x1e");
    bc_fill(&m, 12, OCW_MAX_MEMBER_LIST);
    oca_model_broadcast_check(&m, 12, "@channel all hands", &v);
    CHECK(v.act == OCA_BC_CONFIRM && v.whom[0] && !strpbrk(v.whom, "0123456789"));
    CHECK(strstr(v.title, v.whom) && !strpbrk(v.title, "0123456789"));
    oca_model_free(&m);
}

/* The same judgement for a DM and a group DM, each by its own member list
 * (REQ-221): the daemon applies the workspace's rule in every conversation, so
 * the sender is told before sending into one as into a channel, and the
 * confirmation calls it a conversation. An encrypted DM's body the daemon
 * cannot read: it stores no broadcast row there, so a broadcast notifies
 * nobody whoever writes it, and the sender is told so without the list. */
static void bc_dm(oca_model *m, uint64_t cid, const uint64_t *peers, uint16_t n, uint8_t e2e) {
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = cid; e.status = 1; e.op = OCW_CHANNEL_KIND_DM;
    if (n == 1) e.user_id = peers[0];
    e.n_peers = n;
    for (uint16_t k = 0; k < n && k < 9; k++) e.peers[k] = peers[k];
    e.e2e = e2e;
    oca_model_apply(m, &e);
}
static void test_broadcast_check_dm(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    bc_me(&m, OCW_ROLE_MEMBER);
    const uint64_t one[] = { 2 }, six[] = { 1, 2, 3, 4, 5, 6 };
    bc_dm(&m, 20, one, 1, 0);          /* a DM */
    bc_dm(&m, 21, six, 6, 0);          /* a group DM of six */
    bc_dm(&m, 22, one, 1, 1);          /* an encrypted DM */
    oca_bc_check v;
    char tok[24]; size_t n = 0;

    /* Under a threshold, nothing is known until the DM's own list is in. */
    bc_settings(&m, "broadcast_mentions\x1f" "admins\x1e" "broadcast_large\x1f" "5\x1e");
    oca_model_broadcast_check(&m, 20, "@here lunch?", &v);
    CHECK(v.act == OCA_BC_LOAD && !strcmp(v.token, "@here") && strstr(v.note, v.token));
    oca_model_broadcast_check(&m, 21, "@here lunch?", &v);
    CHECK(v.act == OCA_BC_LOAD);
    oca_model_broadcast_check(&m, 20, "lunch, @bob?", &v);
    CHECK(v.act == OCA_BC_SEND && !v.note[0]);

    /* The DM's list: two people, under the threshold, notifies, said nothing. */
    bc_fill(&m, 20, 2);
    CHECK(oca_model_broadcast_will_notify(&m, 20, "@here lunch?", tok, sizeof tok, &n) == 1 && n == 2);
    oca_model_broadcast_check(&m, 20, "@here lunch?", &v);
    CHECK(v.act == OCA_BC_SEND && !v.note[0] && !v.title[0]);
    /* ...and the group DM's is not the DM's. */
    oca_model_broadcast_check(&m, 21, "@here lunch?", &v);
    CHECK(v.act == OCA_BC_LOAD);

    /* The group DM's list: six, over the threshold. A member under `admins`
     * notifies nobody, and is told; an admin is asked, naming how many. */
    bc_fill(&m, 21, 6);
    oca_model_broadcast_check(&m, 21, "@channel lunch?", &v);
    CHECK(v.act == OCA_BC_NOTE && !strcmp(v.token, "@channel") && strstr(v.note, v.token) && !v.title[0]);
    bc_me(&m, OCW_ROLE_ADMIN);
    oca_model_broadcast_check(&m, 21, "@channel lunch?", &v);
    CHECK(v.act == OCA_BC_CONFIRM && strtol(v.whom, NULL, 10) == 6 && strstr(v.title, v.whom));
    CHECK(strstr(v.why, v.token) && strstr(v.why, "conversation") && !strstr(v.why, "channel."));
    /* `nobody`: not even an admin, in a conversation that large. */
    bc_settings(&m, "broadcast_mentions\x1f" "nobody\x1e" "broadcast_large\x1f" "5\x1e");
    oca_model_broadcast_check(&m, 21, "@everyone lunch?", &v);
    CHECK(v.act == OCA_BC_NOTE && !strcmp(v.token, "@everyone"));
    /* Under the threshold the rule does not apply: a DM of two notifies. */
    bc_fill(&m, 20, 2);
    oca_model_broadcast_check(&m, 20, "@everyone lunch?", &v);
    CHECK(v.act == OCA_BC_SEND);
    /* No threshold: every conversation is large, answered without a list. */
    bc_settings(&m, "broadcast_mentions\x1f" "nobody\x1e" "broadcast_large\x1f" "0\x1e");
    oca_model_broadcast_check(&m, 21, "@here lunch?", &v);
    CHECK(v.act == OCA_BC_NOTE);
    bc_settings(&m, "broadcast_mentions\x1f" "admins\x1e" "broadcast_large\x1f" "0\x1e");
    bc_me(&m, OCW_ROLE_MEMBER);
    oca_model_broadcast_check(&m, 21, "@here lunch?", &v);
    CHECK(v.act == OCA_BC_NOTE);
    bc_me(&m, OCW_ROLE_ADMIN);
    oca_model_broadcast_check(&m, 21, "@here lunch?", &v);
    CHECK(v.act == OCA_BC_SEND);

    /* An encrypted DM: notifies nobody under every rule, the most permissive
     * included, its list loaded or not, and the note says why. */
    bc_settings(&m, "broadcast_mentions\x1f" "everyone\x1e" "broadcast_large\x1f" "0\x1e");
    CHECK(oca_model_broadcast_will_notify(&m, 22, "@here hi", tok, sizeof tok, &n) == 0);
    oca_model_broadcast_check(&m, 22, "@here hi", &v);
    CHECK(v.act == OCA_BC_NOTE && strstr(v.note, "@here") && strstr(v.note, "encrypted"));
    bc_settings(&m, "broadcast_mentions\x1f" "everyone\x1e" "broadcast_large\x1f" "5\x1e");
    oca_model_broadcast_check(&m, 22, "@here hi", &v);    /* its list not loaded: not asked for */
    CHECK(v.act == OCA_BC_NOTE && strstr(v.note, "encrypted"));
    bc_fill(&m, 22, 2);
    oca_model_broadcast_check(&m, 22, "@channel hi", &v);
    CHECK(v.act == OCA_BC_NOTE && !strcmp(v.token, "@channel"));
    oca_model_broadcast_check(&m, 22, "hi @bob", &v);
    CHECK(v.act == OCA_BC_SEND && !v.note[0]);
    /* The plain DM with the same person is not encrypted: it notifies. */
    bc_fill(&m, 20, 2);
    oca_model_broadcast_check(&m, 20, "@here hi", &v);
    CHECK(v.act == OCA_BC_SEND);
    oca_model_free(&m);
}

/* The workspace's own sender (USER_LIST `flags`): named as the workspace,
 * kept out of the roster every list of people is drawn from. */
static void test_workspace_sender_model(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 1; e.body = strdup("alice");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 7; e.body = strdup("Workspace"); e.user_system = 1;
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(m.n_users == 1 && m.users[0].user_id == 1);
    CHECK(oca_model_is_workspace_sender(&m, 7) && !oca_model_is_workspace_sender(&m, 1));
    CHECK(!oca_model_is_workspace_sender(&m, 0));
    CHECK(!strcmp(oca_model_user_name(&m, 7), "Workspace"));
    /* Its notices are news to nobody: they count as unread for no one,
     * and a person's message after them does (oct_notify_decide's `own`). */
    m.user_id = 1;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 40; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.body = strdup("room");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 40; e.message_id = 100; e.author_id = 7;
    e.body = strdup("@bob joined the workspace.");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    const oca_channel *c = oca_model_channel(&m, 40);
    CHECK(c && c->unread == 0);
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 40; e.message_id = 101; e.author_id = 9;
    e.body = strdup("hello");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    c = oca_model_channel(&m, 40);
    CHECK(c && c->unread == 1);
    oca_model_free(&m);
}

/* A broadcast mentions the reader only when the daemon stored a broadcast
 * mention row for the message (REQ-221): the message's `broadcast_stored`,
 * whatever the workspace's rule and whatever member list the client holds. */
static void test_broadcast_mentions_me(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 1; e.body = strdup("ada"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    const char *b = "@channel standup";
    CHECK(oca_model_mentions_me_in(&m, 1, b, strlen(b)) == 1);         /* stored */
    CHECK(oca_model_mentions_me_in(&m, 0, b, strlen(b)) == 0);         /* held: text */
    const char *p2 = "@ada and @channel";
    CHECK(oca_model_mentions_me_in(&m, 0, p2, strlen(p2)) == 1);       /* by name, stored or not */
    const char *q = "@bob only";
    CHECK(oca_model_mentions_me_in(&m, 1, q, strlen(q)) == 0);         /* a row, but no broadcast now */
    oca_model_free(&m);
}

/* A mention or a keyword inside a spoiler counts for nothing; the same outside
 * it, in the same message, still does (MARKDOWN.md §1d). */
static void test_spoiler_mentions_me(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 1; e.body = strdup("ada"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    const char *hid[] = { "guess >!@ada!< now", "guess >!<@U1>!< now", ">!@channel!< standup",
                          "```spoiler\n@ada and @everyone\n```" };
    for (size_t i = 0; i < sizeof hid / sizeof hid[0]; i++) {
        CHECK(oca_model_mentions_me(&m, hid[i], strlen(hid[i])) == 0);
        CHECK(oca_model_mentions_me_in(&m, 1, hid[i], strlen(hid[i])) == 0);
    }
    const char *seen = ">!@ada!< and @ada";
    CHECK(oca_model_mentions_me(&m, seen, strlen(seen)) == 1);
    CHECK(oca_model_mentions_me_in(&m, 0, seen, strlen(seen)) == 1);
    const char *bc = ">!@ada!< and @channel";
    CHECK(oca_model_mentions_me(&m, bc, strlen(bc)) == 1);         /* any broadcast, as before */
    CHECK(oca_model_mentions_me_in(&m, 1, bc, strlen(bc)) == 1);
    CHECK(oca_model_mentions_me_in(&m, 0, bc, strlen(bc)) == 0);

    snprintf(m.kw_terms[0], sizeof m.kw_terms[0], "%s", "deploy");
    m.n_kw_terms = 1;
    size_t at = 0, n = 0;
    CHECK(oca_model_keyword_hit(&m, "only >!deploy!<", 15, &at, &n) == 0);
    CHECK(oca_model_keyword_hit(&m, ">!deploy!< and deploy", 21, &at, &n) == 1 && at == 15 && n == 6);
    oca_model_free(&m);
}

/* The id form (<@U42>) mentions the reader whose id it is, whatever its label,
 * and shows as the roster's name (REQ-221, ARCH-89). */
static void test_id_mentions(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 1; e.body = strdup("ada"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    const char *a = "standup <@U1> now";
    CHECK(oca_model_mentions_me_in(&m, 0, a, strlen(a)) == 1);
    CHECK(oca_model_mentions_me(&m, a, strlen(a)) == 1);
    const char *b = "<@U2|ada> only";                 /* a label is not a name */
    CHECK(oca_model_mentions_me_in(&m, 0, b, strlen(b)) == 0);
    CHECK(oca_model_mentions_me(&m, b, strlen(b)) == 0);
    const char *c = "<@U1|someone> hi";
    CHECK(oca_model_mentions_me_in(&m, 0, c, strlen(c)) == 1);

    const char *d = "<@U1> and <@U2|old> and <@U9>";
    char *shown = oca_model_mention_display(&m, d, strlen(d));
    /* contract: MARKDOWN.md, an id-form mention is shown as @ and the name */
    CHECK(shown && strcmp(shown, "@ada and @bob and <@U9>") == 0);
    free(shown);
    CHECK(oca_model_mention_display(&m, "@ada plain", 10) == NULL);   /* nothing to change */
    oca_model_free(&m);
}

/* The same answer where it is counted, in a channel whose member list is not
 * loaded -- every channel but the open one -- under a rule whose answer is the
 * channel's size: a stored broadcast is a mention (the badge's priority count,
 * a thread reply's toast), a held one is not. And an edit, which stores no
 * mentions, leaves the flag as the send set it: the current body decides
 * whether there is a broadcast, the flag whether it counts. */
static void bc_message(oca_model *m, uint64_t mid, const char *body, uint8_t stored) {
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 40; e.message_id = mid; e.author_id = 2;
    e.server_time = mid; e.broadcast_stored = stored; e.body = strdup(body);
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body);
}
static const oca_msg *bc_find(oca_model *m, uint64_t mid) {
    const oca_channel *c = oca_model_channel(m, 40);
    for (size_t i = 0; c && i < c->n_msgs; i++) if (c->msgs[i].message_id == mid) return &c->msgs[i];
    return NULL;
}
static void bc_edit(oca_model *m, uint64_t mid, const char *body) {
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_EDIT; e.channel_id = 40; e.message_id = mid; e.body = strdup(body);
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body);
}
/* Whether message `mid`, as the model holds it now, mentions the reader. */
static int bc_counts(oca_model *m, uint64_t mid) {
    const oca_msg *x = bc_find(m, mid);
    return x && x->body && oca_model_mentions_me_in(m, x->broadcast_stored, x->body, strlen(x->body));
}
/* A muted person (MUTED_USERS): the list folds into the model, and their
 * messages -- a mention of me included -- count as unread for nothing here,
 * while the same from someone else still does. Unmuting puts them back. */
static void test_muted_people_model(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 1; e.body = strdup("ada"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 40; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 1; e.body = strdup("room"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;

    /* bob muted: the event carries the whole list, and the model takes it. */
    uint32_t seq0 = m.muted_seq;
    memset(&e, 0, sizeof e); e.type = OCA_EV_MUTED_USERS;
    e.ids = calloc(1, sizeof *e.ids); e.ids[0] = 2; e.n_ids = 1;
    oca_model_apply(&m, &e);
    free(e.ids);
    CHECK(oca_model_is_muted_user(&m, 2) && !oca_model_is_muted_user(&m, 1) && m.muted_seq != seq0);

    bc_message(&m, 200, "hello there", 0);
    bc_message(&m, 201, "@ada look at this", 0);
    const oca_channel *c = oca_model_channel(&m, 40);
    CHECK(c && c->unread == 0 && c->priority_unread == 0);

    /* Unmuted: the next message from bob counts again, the mention as priority. */
    memset(&e, 0, sizeof e); e.type = OCA_EV_MUTED_USERS; e.ids = NULL; e.n_ids = 0;
    oca_model_apply(&m, &e);
    CHECK(!oca_model_is_muted_user(&m, 2));
    bc_message(&m, 202, "@ada again", 0);
    c = oca_model_channel(&m, 40);
    CHECK(c && c->unread == 1 && c->priority_unread == 1);
    oca_model_free(&m);
}

static void test_broadcast_stored_model(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 1; e.body = strdup("ada"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    bc_settings(&m, "broadcast_mentions\x1f" "admins\x1e" "broadcast_large\x1f" "5\x1e");
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 40; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 1; e.body = strdup("small"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(m.chanmem_channel != 40);                      /* its size is not known here */

    bc_message(&m, 100, "@channel standup", 1);          /* a member's, in a small channel */
    const oca_channel *c = oca_model_channel(&m, 40);
    CHECK(c && c->unread == 1 && c->priority_unread == 1);
    bc_message(&m, 101, "@channel lunch", 0);            /* the daemon held it */
    c = oca_model_channel(&m, 40);
    CHECK(c && c->unread == 2 && c->priority_unread == 1);
    CHECK(bc_find(&m, 100) && bc_find(&m, 100)->broadcast_stored == 1);
    CHECK(bc_find(&m, 101) && bc_find(&m, 101)->broadcast_stored == 0);

    /* The same in a thread reply, which the model keeps only as a notice. */
    memset(&e, 0, sizeof e); e.type = OCA_EV_THREAD_REPLY; e.channel_id = 40; e.parent_id = 100;
    e.message_id = 102; e.author_id = 2; e.server_time = 102; e.count = 1; e.participant = 1;
    e.broadcast_stored = 1; e.body = strdup("@here look"); oca_model_apply(&m, &e); free(e.body);
    memset(&e, 0, sizeof e); e.type = OCA_EV_THREAD_REPLY; e.channel_id = 40; e.parent_id = 100;
    e.message_id = 103; e.author_id = 2; e.server_time = 103; e.count = 2; e.participant = 1;
    e.broadcast_stored = 0; e.body = strdup("@here again"); oca_model_apply(&m, &e); free(e.body);
    CHECK(m.n_notices == 2 && m.notices[0].mentioned == 1 && m.notices[1].mentioned == 0);

    /* A stored broadcast: an edit that removes it is no mention, and a later
     * edit that puts it back is one again -- the row is still the send's. */
    CHECK(bc_counts(&m, 100) == 1);
    bc_edit(&m, 100, "standup at ten");
    CHECK(bc_find(&m, 100) && bc_find(&m, 100)->broadcast_stored == 1);
    CHECK(bc_counts(&m, 100) == 0);
    bc_edit(&m, 100, "@channel standup at ten");
    CHECK(bc_find(&m, 100) && bc_find(&m, 100)->broadcast_stored == 1);
    CHECK(bc_counts(&m, 100) == 1);

    /* A held one never counts, through the same edits. */
    CHECK(bc_counts(&m, 101) == 0);
    bc_edit(&m, 101, "lunch at one");
    bc_edit(&m, 101, "@channel lunch at one");
    CHECK(bc_find(&m, 101) && bc_find(&m, 101)->broadcast_stored == 0);
    CHECK(bc_counts(&m, 101) == 0);

    /* Nor does one an edit adds to a message whose send had none. */
    bc_message(&m, 104, "plain words", 0);
    bc_edit(&m, 104, "now @everyone");
    CHECK(bc_find(&m, 104) && bc_find(&m, 104)->broadcast_stored == 0);
    CHECK(bc_counts(&m, 104) == 0);
    oca_model_free(&m);
}

/* A time token in an excerpt reads in the reader's own zone and clock
 * (MARKDOWN.md §1c). The zones are POSIX TZ rules, so no zone database is
 * needed: UTC-8, UTC+5:30 and UTC+14, across the date line. The token is now,
 * to the minute on the held clock, so it is today in every zone, and shows the
 * time alone however long the test takes: the minute does not turn under it. */
static void test_time_preview(void) {
    const char *saved = getenv("TZ");
    char keep[64] = "";
    if (saved) snprintf(keep, sizeof keep, "%s", saved);
    ocs_clock_hold(OC_TEST_MONO_MS, 1773155220000ull);
    int64_t now = (int64_t)ocs_clock_wall_ms();
    char tok[48], body[96];
    oct_rt_time_token(now, tok, sizeof tok);
    snprintf(body, sizeof body, "standup %s", tok);
    static const struct { const char *tz; int off; int h12; } Z[] = {
        { "PST8", -480, 0 }, { "IST-5:30", 330, 1 }, { "LINT-14", 840, 0 }, { "UTC0", 0, 1 },
    };
    for (size_t k = 0; k < sizeof Z / sizeof Z[0]; k++) {
        setenv("TZ", Z[k].tz, 1);
        tzset();
        oca_model m; oca_model_init(&m);
        oca_model_set_clock12(&m, Z[k].h12);
        oct_rt_clock want_clock = { Z[k].off, !Z[k].h12, 0, now, NULL };
        char want[64], line[128];
        int64_t lm = now / 1000 + Z[k].off * 60;
        int hh = (int)(((lm % 86400) + 86400) % 86400 / 3600), mi = (int)(((lm % 3600) + 3600) % 3600 / 60);
        if (Z[k].h12) snprintf(want, sizeof want, "standup %d:%02d %s", hh % 12 ? hh % 12 : 12, mi, hh < 12 ? "AM" : "PM");
        else          snprintf(want, sizeof want, "standup %02d:%02d", hh, mi);
        oct_rt_clock got_clock;
        oca_model_clock(&m, now, &got_clock);
        CHECK(got_clock.tz_min == want_clock.tz_min && got_clock.time24 == want_clock.time24);
        oca_ev e;
        memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 74; e.status = 1; e.op = OCW_CHANNEL_KIND;
        e.body = strdup("room");
        oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 74; e.message_id = 5; e.author_id = 2;
        e.body = strdup(body);
        oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        const oca_channel *c = oca_model_channel(&m, 74);
        oca_model_msg_preview(&m, c ? &c->msgs[0] : NULL, line, sizeof line);
        if (strcmp(line, want) != 0) printf("    %s: preview \"%s\", wanted \"%s\"\n", Z[k].tz, line, want);
        CHECK(c && strcmp(c->preview, want) == 0);
        CHECK(strcmp(line, want) == 0);
        oca_model_free(&m);
    }
    if (saved) setenv("TZ", keep, 1); else unsetenv("TZ");
    tzset();
    ocs_clock_release();
}

/* An edit to the conversation's newest message, by the preview's author, is
 * what the sidebar's preview then shows (REQ-051): fixing what you just sent
 * fixes the line under the conversation's name too. An edit to an older
 * message leaves the preview alone. */
static void test_edit_preview(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 76; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.body = strdup("room");
    oca_model_apply(&m, &e); free(e.body);
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 76; e.message_id = 8; e.author_id = 2;
    e.body = strdup("the first line");
    oca_model_apply(&m, &e); free(e.body);
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 76; e.message_id = 9; e.author_id = 2;
    e.body = strdup("lunch at noon tomorow");
    oca_model_apply(&m, &e); free(e.body);
    const oca_channel *c = oca_model_channel(&m, 76);
    CHECK(c && strcmp(c->preview, "lunch at noon tomorow") == 0);

    /* The older one: its text changes, the preview does not. */
    memset(&e, 0, sizeof e); e.type = OCA_EV_EDIT; e.channel_id = 76; e.message_id = 8;
    e.body = strdup("the first line, fixed");
    oca_model_apply(&m, &e); free(e.body);
    c = oca_model_channel(&m, 76);
    CHECK(c && c->n_msgs == 2 && strcmp(c->msgs[0].body, "the first line, fixed") == 0);
    CHECK(c && strcmp(c->preview, "lunch at noon tomorow") == 0);

    /* The newest: the preview takes the new text. */
    memset(&e, 0, sizeof e); e.type = OCA_EV_EDIT; e.channel_id = 76; e.message_id = 9;
    e.body = strdup("lunch at noon tomorrow");
    oca_model_apply(&m, &e); free(e.body);
    c = oca_model_channel(&m, 76);
    CHECK(c && c->msgs[1].edited && strcmp(c->preview, "lunch at noon tomorrow") == 0);
    oca_model_free(&m);
}

/* A spoiler never shows in an excerpt (MARKDOWN.md §1d): the sidebar's
 * preview, the one-line text a toast or a screen reader gets, and a thread
 * reply's toast. */
static void test_spoiler_preview(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 75; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.body = strdup("room");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 75; e.message_id = 6; e.author_id = 2;
    e.body = strdup("it was >!the butler!<");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    const oca_channel *c = oca_model_channel(&m, 75);
    /* contract: the excerpt wording MARKDOWN.md §1d specifies */
    CHECK(c && strcmp(c->preview, "it was [spoiler]") == 0);
    char line[128];
    oca_model_msg_preview(&m, c ? &c->msgs[0] : NULL, line, sizeof line);
    CHECK(!strstr(line, "butler"));
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 75; e.message_id = 7; e.author_id = 2;
    e.body = strdup("```spoiler Ending\nshe lives\n```");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    c = oca_model_channel(&m, 75);
    /* contract: the excerpt wording MARKDOWN.md §1d specifies */
    CHECK(c && strcmp(c->preview, "[spoiler: Ending]") == 0);

    /* In a table cell, and in the old form, which hides nothing and needs no
     * table to reach the excerpt. */
    char cl[128];
    oca_model_line(&m, 2, NULL, 0, "| a |\n|---|\n| >!the butler!< |", cl, sizeof cl);
    CHECK(strstr(cl, "Table: 1 row") == cl && !strstr(cl, "butler"));
    oca_model_line(&m, 2, NULL, 0, ">!the butler!<", cl, sizeof cl);
    CHECK(strcmp(cl, "[spoiler]") == 0);
    oca_model_line(&m, 2, NULL, 1, ">!the butler!< did it", cl, sizeof cl);
    /* contract: the excerpt wording MARKDOWN.md §1d specifies */
    CHECK(!strstr(cl, "butler") && strstr(cl, "[spoiler] did it"));
    /* The covered /me line the terminal client shows is this excerpt: a block
     * holding the table the limit falls on is hidden whole there too. */
    {
        static char blk[2048];
        size_t o = (size_t)snprintf(blk, sizeof blk, "```spoiler\nthe butler\n");
        for (int i = 0; i < 33; i++) o += (size_t)snprintf(blk + o, sizeof blk - o, "| a |\n|---|\n| b |\n\n");
        snprintf(blk + o, sizeof blk - o, "```");
        char big[256];
        oca_model_line(NULL, 2, "ada", 1, blk, big, sizeof big);
        CHECK(!strstr(big, "butler"));
        /* contract: the excerpt wording MARKDOWN.md §1d specifies */
        CHECK(strncmp(big, "ada [spoiler]", 13) == 0);
    }
    oca_model_line(&m, 2, NULL, 0, "||plain||", cl, sizeof cl);
    CHECK(strcmp(cl, "||plain||") == 0);

    /* Each other surface, from what the model keeps to the line it is shown as
     * (oca_model_line, every excerpt's one path): a toast, the activity feed, a
     * thread's row, a pinned message and a saved one. */
    const char *const hid = "it was >!the butler!<";
    /* contract: the excerpt wording MARKDOWN.md §1d specifies */
    const char *const want = "it was [spoiler]";
    memset(&e, 0, sizeof e); e.type = OCA_EV_THREAD_REPLY; e.channel_id = 75; e.parent_id = 6;
    e.message_id = 8; e.author_id = 2; e.server_time = 8; e.count = 1; e.participant = 1;
    e.body = strdup(hid); oca_model_apply(&m, &e); free(e.body);
    CHECK(m.n_notices == 1 && strcmp(m.notices[0].body, want) == 0);
    oca_model_line(&m, m.notices[0].author_id, NULL, m.notices[0].action, m.notices[0].body, line, sizeof line);
    CHECK(strcmp(line, want) == 0);

    oca_model_activity_begin(&m);
    memset(&e, 0, sizeof e); e.type = OCA_EV_ACTIVITY; e.message_id = 6; e.channel_id = 75; e.user_id = 2;
    e.body = strdup(hid); oca_model_apply(&m, &e); free(e.body);
    CHECK(m.n_activity == 1);
    memset(&e, 0, sizeof e); e.type = OCA_EV_ACTIVITY_END; oca_model_apply(&m, &e);
    CHECK(m.activity_loading == 0 && m.activity_pending == 0);
    if (m.n_activity == 1) {
        oca_model_line(&m, m.activity[0].actor_id, NULL, m.activity[0].action, m.activity[0].text, line, sizeof line);
        CHECK(strcmp(line, want) == 0);
    }

    oca_model_threads_begin(&m);
    memset(&e, 0, sizeof e); e.type = OCA_EV_THREAD_SUMMARY; e.channel_id = 75; e.message_id = 6; e.following = 1;
    e.author_id = 2; e.body = strdup(hid); oca_model_apply(&m, &e); free(e.body);
    CHECK(m.n_threads == 1 && m.threads && m.threads[0].preview);
    if (m.n_threads == 1 && m.threads[0].preview) {
        oca_model_line(&m, m.threads[0].root_author, NULL, m.threads[0].action, m.threads[0].preview, line, sizeof line);
        CHECK(strcmp(line, want) == 0);
    }

    oca_model_pinlist_begin(&m, 75);
    memset(&e, 0, sizeof e); e.type = OCA_EV_PINNED_MSG; e.channel_id = 75; e.message_id = 6; e.author_id = 2;
    e.body = strdup(hid); oca_model_apply(&m, &e); free(e.body);
    CHECK(m.n_pins == 1);
    if (m.n_pins == 1) {
        oca_model_line(&m, m.pins[0].author_id, NULL, m.pins[0].action, m.pins[0].body, line, sizeof line);
        CHECK(strcmp(line, want) == 0);
    }

    oca_model_saved_begin(&m);
    memset(&e, 0, sizeof e); e.type = OCA_EV_SAVED_MSG; e.channel_id = 75; e.message_id = 6; e.author_id = 2;
    e.body = strdup(hid); oca_model_apply(&m, &e); free(e.body);
    CHECK(m.n_saved == 1);
    if (m.n_saved == 1) {
        oca_model_line(&m, m.saved[0].author_id, NULL, m.saved[0].action, m.saved[0].body, line, sizeof line);
        CHECK(strcmp(line, want) == 0);
    }
    oca_model_free(&m);
}

static void test_poll_model(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 72; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.body = strdup("room");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 72; e.message_id = 9; e.author_id = 2;
    e.body = strdup(T_POLL);
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(oca_model_poll(&m, 72, 9) == NULL);

    /* My own vote, on blue. */
    memset(&e, 0, sizeof e); e.type = OCA_EV_POLL; e.channel_id = 72; e.message_id = 9;
    e.poll = poll_ev(OCW_POLL_HAS_MINE, 0x2, 0, 1);
    oca_model_apply(&m, &e);
    free(e.poll);
    const oca_poll_view *pv = oca_model_poll(&m, 72, 9);
    CHECK(pv && pv->n_options == 2 && pv->counts[1] == 1 && pv->mine == 0x2);
    CHECK(pv && !(pv->flags & OCW_POLL_HAS_MINE));

    /* Somebody else votes red: the tally moves, my choice stays. */
    memset(&e, 0, sizeof e); e.type = OCA_EV_POLL; e.channel_id = 72; e.message_id = 9;
    e.poll = poll_ev(0, 0, 1, 1);
    oca_model_apply(&m, &e);
    free(e.poll);
    pv = oca_model_poll(&m, 72, 9);
    CHECK(pv && pv->counts[0] == 1 && pv->voters == 2 && pv->mine == 0x2);

    /* Who voted: rows for the poll asked about, none for another. */
    oca_model_voterlist_begin(&m, 9);
    memset(&e, 0, sizeof e); e.type = OCA_EV_POLL_VOTERS; e.message_id = 9; e.user_id = 2; e.poll_option = 1;
    oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e); e.type = OCA_EV_POLL_VOTERS; e.message_id = 8; e.user_id = 3; e.poll_option = 0;
    oca_model_apply(&m, &e);
    CHECK(m.voterlist_open && m.n_voters == 1 && m.voters[0].user_id == 2 && m.voters[0].option == 1);
    oca_model_close_voterlist(&m);
    CHECK(!m.voterlist_open && m.n_voters == 0);

    /* Deleted: no question, no poll -- and a late tally does not bring it back. */
    memset(&e, 0, sizeof e); e.type = OCA_EV_DELETE; e.channel_id = 72; e.message_id = 9;
    oca_model_apply(&m, &e);
    CHECK(oca_model_poll(&m, 72, 9) == NULL);
    memset(&e, 0, sizeof e); e.type = OCA_EV_POLL; e.channel_id = 72; e.message_id = 9;
    e.poll = poll_ev(0, 0, 2, 1);
    oca_model_apply(&m, &e);
    free(e.poll);
    CHECK(oca_model_poll(&m, 72, 9) == NULL);
    oca_model_free(&m);
}

/* The two-tier badge: a channel's plain unread is a dot, a mention a count; in a
 * direct message every unread is to you, so it counts; muted shows neither; and
 * reading clears both. */
static void test_badge_tiers(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 1; e.body = strdup("alice"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 80; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.body = strdup("general"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 81; e.status = 1; e.op = OCW_CHANNEL_KIND_DM;
    e.user_id = 2; oca_model_apply(&m, &e);
    const char *bodies[3] = { "lunch?", "deploy is green", "@alice can you look" };
    for (int i = 0; i < 3; i++) {
        memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 80; e.message_id = (uint64_t)(10 + i);
        e.author_id = 2; e.body = strdup(bodies[i]);
        oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    }
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 81; e.message_id = 20; e.author_id = 2;
    e.body = strdup("ping"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    int n = -1, dot = -1;
    const oca_channel *ch = oca_model_channel(&m, 80), *dm = oca_model_channel(&m, 81);
    CHECK(ch && ch->unread == 3 && ch->priority_unread == 1);
    oca_model_badge(&m, ch, &n, &dot);
    CHECK(n == 1 && dot == 0);                                   /* the mention, counted */
    oca_model_badge(&m, dm, &n, &dot);
    CHECK(n == 1 && dot == 0);                                   /* a DM's every message */
    oca_model_mark_read(&m, 80);
    oca_model_badge(&m, oca_model_channel(&m, 80), &n, &dot);
    CHECK(n == 0 && dot == 0 && oca_model_channel(&m, 80)->priority_unread == 0);
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 80; e.message_id = 30; e.author_id = 2;
    e.body = strdup("no mention here"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    oca_model_badge(&m, oca_model_channel(&m, 80), &n, &dot);
    CHECK(n == 0 && dot == 1);                                   /* plain unread: a dot */
    oca_model_channel(&m, 80)->muted = 1;
    oca_model_badge(&m, oca_model_channel(&m, 80), &n, &dot);
    CHECK(n == 0 && dot == 0);                                   /* muted: nothing */
    oca_model_free(&m);
}

/* Disconnected, nobody reads as present -- yourself least of all: what the model
 * holds is what it was when the line dropped. Back, it is what it says again. */
static void test_presence_offline(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_AUTH_OK; e.user_id = 1; oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e); e.type = OCA_EV_PRESENCE; e.user_id = 1; e.status = OCW_PRESENCE_ONLINE; oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e); e.type = OCA_EV_PRESENCE; e.user_id = 2; e.status = OCW_PRESENCE_AWAY; oca_model_apply(&m, &e);
    CHECK(oca_model_presence_of(&m, 1) == OCW_PRESENCE_ONLINE && oca_model_presence_of(&m, 2) == OCW_PRESENCE_AWAY);
    m.authed = false;                                       /* the line drops */
    CHECK(oca_model_presence_of(&m, 1) == OCW_PRESENCE_OFFLINE && oca_model_presence_of(&m, 2) == OCW_PRESENCE_OFFLINE);
    m.authed = true;
    CHECK(oca_model_presence_of(&m, 2) == OCW_PRESENCE_AWAY);
    oca_model_free(&m);
}

static void test_srvalerts_model(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_AUTH_OK; e.user_id = 4;
    oca_model_apply(&m, &e);
    CHECK(!m.srvalerts_have && m.srvalerts_unacked == 0);             /* a member hears nothing */
    uint32_t seq = m.srvalerts_seq;
    memset(&e, 0, sizeof e); e.type = OCA_EV_SRVALERTS; e.count = 2; e.srvalert_current = 1;
    oca_model_apply(&m, &e);
    CHECK(m.srvalerts_have && m.srvalerts_unacked == 2 && m.srvalerts_current == 1 && m.srvalerts_seq != seq);
    for (int round = 0; round < 2; round++) {
        memset(&e, 0, sizeof e); e.type = OCA_EV_SRVALERT_BEGIN;
        oca_model_apply(&m, &e);
        for (int i = 0; i < 3 - round; i++) {
            memset(&e, 0, sizeof e); e.type = OCA_EV_SRVALERT;
            e.srvalert = calloc(1, sizeof *e.srvalert);
            e.srvalert->id = (uint64_t)(10 + i); e.srvalert->current = i == 0;
            snprintf(e.srvalert->key, sizeof e.srvalert->key, "tls.obtain");
            snprintf(e.srvalert->message, sizeof e.srvalert->message, "failure %d", i);
            oca_model_apply(&m, &e);
            free(e.srvalert);
        }
    }
    {
        char want[32];
        snprintf(want, sizeof want, "failure %d", 1);    /* the second alert's own message, above */
        CHECK(m.n_srvalerts == 2 && m.srvalerts[1].id == 11 && !strcmp(m.srvalerts[1].message, want));
    }
    memset(&e, 0, sizeof e); e.type = OCA_EV_AUTH_OK; e.user_id = 4;     /* a new session */
    oca_model_apply(&m, &e);
    CHECK(!m.srvalerts_have && m.n_srvalerts == 0);
    oca_model_free(&m);
}

static void test_channel_info_seq(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 50; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.body = strdup("room");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    const oca_channel *c = oca_model_channel(&m, 50);
    CHECK(c != NULL);
    uint32_t first = c ? c->info_seq : 0;
    CHECK(first != 0);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 51; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.body = strdup("other");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    c = oca_model_channel(&m, 50);
    CHECK(c && c->info_seq == first);                   /* another channel's */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 50; e.status = 1; e.op = OCW_CHANNEL_KIND;
    oca_model_apply(&m, &e);                              /* the same state again */
    c = oca_model_channel(&m, 50);
    CHECK(c && c->info_seq == first + 1);
    oca_model_free(&m);
}

/* The client's half of the one notify decision (ARCH-89, ARCH-103).
 *
 * oca_model_notify_scan gathers the inputs and asks oct_notify_decide, the same
 * function the daemon's push query asks — so what is worth testing here is not
 * the precedence order (test_push sweeps that against the daemon over all 192
 * states) but the SCAN: which messages it considers at all. That is where the
 * client's copy was wrong in ways the shared rule could not see, because it was
 * never asked about the messages that were skipped. */
static void test_notify_scan(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;

    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 1; e.body = strdup("alice"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob");   oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 10; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 1; e.body = strdup("general"); e.server_time = 10;
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;

    oca_channel *c = oca_model_channel(&m, 10);
    CHECK(c != NULL);
    if (!c) { oca_model_free(&m); return; }
    c->notify_level = OCW_NOTIFY_MENTIONS;

    /* A BATCH: a message that names me, then two that do not. The tick sees all
     * three at once. Sampling only the newest — which is what the toast gate
     * used to do — asks the rule about "afternoon all" and gets silence, so the
     * mention two rows above it is never announced at all. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 1; e.author_id = 2;
    e.server_time = 100; e.body = strdup("@alice can you look"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 2; e.author_id = 2;
    e.server_time = 200; e.body = strdup("never mind"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 3; e.author_id = 2;
    e.server_time = 300; e.body = strdup("afternoon all"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;

    int men = 0, kw = 0, vip = 0;
    const oca_msg *pick = oca_model_notify_scan(&m, c, 0, 0, 0, &men, &kw, &vip);
    CHECK(pick != NULL);
    if (pick) CHECK(pick->message_id == 1);   /* the only one that notifies */
    CHECK(men == 1);
    CHECK(kw == 0 && vip == 0);

    /* `since_id` is honoured: nothing above message 3 is new. */
    pick = oca_model_notify_scan(&m, c, 3, 0, 0, &men, &kw, &vip);
    CHECK(pick == NULL);
    CHECK(men == 0);   /* the out-params are cleared, not left from last time */

    /* The NEWEST notifying message is the subject when several qualify, and the
     * flags are the OR across all of them — the sound and the taskbar flash ask
     * "did any of this name me?", not "did the last one?". */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 4; e.author_id = 2;
    e.server_time = 400; e.body = strdup("@alice again"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    pick = oca_model_notify_scan(&m, c, 0, 0, 0, &men, &kw, &vip);
    if (pick) CHECK(pick->message_id == 4);
    CHECK(men == 1);

    /* A DELETED message is not news. The tombstone stays for the reader, but it
     * has no body to preview and nothing left to interrupt for — this used to
     * raise a toast with an empty body. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_DELETE; e.channel_id = 10; e.message_id = 4; oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_DELETE; e.channel_id = 10; e.message_id = 1; oca_model_apply(&m, &e);
    pick = oca_model_notify_scan(&m, c, 0, 0, 0, &men, &kw, &vip);
    CHECK(pick == NULL);        /* both mentions are tombstones now */
    CHECK(men == 0);

    /* My OWN message never notifies me, whatever it says. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 5; e.author_id = 1;
    e.server_time = 500; e.body = strdup("@alice talking to myself");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    pick = oca_model_notify_scan(&m, c, 0, 0, 0, &men, &kw, &vip);
    CHECK(pick == NULL);

    /* The shared rule still governs: mute silences a mention, and so does the
     * schedule and the pause. Precedence itself is test_push's sweep; this only
     * proves the scan actually routes through it rather than deciding on its
     * own. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 6; e.author_id = 2;
    e.server_time = 600; e.body = strdup("@alice one more"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(oca_model_notify_scan(&m, c, 5, 0, 0, NULL, NULL, NULL) != NULL);
    CHECK(oca_model_notify_scan(&m, c, 5, 1, 0, NULL, NULL, NULL) == NULL);   /* quiet */
    CHECK(oca_model_notify_scan(&m, c, 5, 0, 1, NULL, NULL, NULL) == NULL);   /* paused */
    c->muted = 1;
    CHECK(oca_model_notify_scan(&m, c, 5, 0, 0, NULL, NULL, NULL) == NULL);   /* muted */
    c->muted = 0;

    /* A KEYWORD hit passes the MENTIONS level as an @-mention does (REQ-135),
     * through the same scanner the daemon resolved with (ARCH-103) — the client
     * used to ignore keywords entirely, so the phone rang and the desktop did
     * not. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 7; e.author_id = 2;
    e.server_time = 700; e.body = strdup("the deploy is done"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(oca_model_notify_scan(&m, c, 6, 0, 0, NULL, NULL, NULL) == NULL);
    snprintf(m.kw_terms[0], sizeof m.kw_terms[0], "deploy");
    m.n_kw_terms = 1;
    men = kw = vip = 0;
    pick = oca_model_notify_scan(&m, c, 6, 0, 0, &men, &kw, &vip);
    CHECK(pick != NULL);
    if (pick) CHECK(pick->message_id == 7);
    CHECK(kw == 1 && men == 0);
    /* Still inside the level, not around it: mute and the schedule silence a
     * keyword exactly as they silence a mention. */
    CHECK(oca_model_notify_scan(&m, c, 6, 1, 0, NULL, NULL, NULL) == NULL);
    m.n_kw_terms = 0;

    /* A PRIORITY PERSON pierces the level, the schedule and the pause alike —
     * the one input that says WHO where the rest say WHEN. Mute is the
     * deliberate limit and still wins. */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 8; e.author_id = 2;
    e.server_time = 800; e.body = strdup("morning"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(oca_model_notify_scan(&m, c, 7, 1, 1, NULL, NULL, NULL) == NULL);
    m.pri_people[0] = 2; m.n_pri_people = 1;
    men = kw = vip = 0;
    pick = oca_model_notify_scan(&m, c, 7, 1, 1, &men, &kw, &vip);
    CHECK(pick != NULL);            /* through both the schedule and the pause */
    CHECK(vip == 1);
    c->muted = 1;
    CHECK(oca_model_notify_scan(&m, c, 7, 0, 0, NULL, NULL, NULL) == NULL);
    c->muted = 0;

    oca_model_free(&m);
}

/* A person's own channel colours: set, change, clear, the cap, the value's
 * size, and the setting's round trip. */
static void test_chan_colors(void) {
    oca_chan_colors c; memset(&c, 0, sizeof c);
    CHECK(oca_chan_color_of(&c, 12) == 0);
    CHECK(oca_chan_color_set(&c, 12, 3) == OCA_CHAN_COLOR_OK && oca_chan_color_of(&c, 12) == 3);
    CHECK(oca_chan_color_set(&c, 12, 5) == OCA_CHAN_COLOR_OK && oca_chan_color_of(&c, 12) == 5 && c.n == 1);
    CHECK(oca_chan_color_set(&c, 12, 0) == OCA_CHAN_COLOR_OK && oca_chan_color_of(&c, 12) == 0 && c.n == 0);
    CHECK(oca_chan_color_set(&c, 12, 0) == OCA_CHAN_COLOR_OK);                   /* clearing none */
    CHECK(oca_chan_color_set(&c, 12, OCA_CHAN_COLOR_COUNT + 1) == OCA_CHAN_COLOR_BAD && c.n == 0);
    CHECK(oca_chan_color_set(&c, 0, 1) == OCA_CHAN_COLOR_BAD);

    /* 64 channels across all 8 colours fit, and the 65th is refused, the map
     * as it was. */
    for (uint64_t id = 1; id <= OCA_CHAN_COLORS_MAX; id++)
        CHECK(oca_chan_color_set(&c, id, (uint8_t)(1 + id % OCA_CHAN_COLOR_COUNT)) == OCA_CHAN_COLOR_OK);
    CHECK(c.n == OCA_CHAN_COLORS_MAX);
    oca_chan_colors before = c;
    CHECK(oca_chan_color_set(&c, 999, 2) == OCA_CHAN_COLOR_FULL);
    CHECK(memcmp(&before, &c, sizeof c) == 0);
    char enc[OCW_SETTING_VALUE_MAX];
    size_t need = oca_chan_colors_encode(&c, enc, sizeof enc);
    CHECK(need < OCW_SETTING_VALUE_MAX && need == strlen(enc));
    CHECK(strncmp(enc, "1:8,16,", 7) == 0);                 /* grouped: the colour once */
    oca_chan_colors back; oca_chan_colors_parse(&back, enc);
    CHECK(back.n == c.n);
    for (uint64_t id = 1; id <= OCA_CHAN_COLORS_MAX; id++)
        CHECK(oca_chan_color_of(&back, id) == oca_chan_color_of(&c, id));
    char enc2[OCW_SETTING_VALUE_MAX];
    oca_chan_colors_encode(&back, enc2, sizeof enc2);
    CHECK(strcmp(enc, enc2) == 0);

    /* Long ids: the colour whose value would not fit a setting is refused. */
    memset(&c, 0, sizeof c);
    int refused = 0, set = 0;
    for (uint64_t k = 0; k < OCA_CHAN_COLORS_MAX; k++) {
        int r = oca_chan_color_set(&c, 18000000000000000000ull + k, (uint8_t)(1 + k % 2));
        if (r == OCA_CHAN_COLOR_TOO_LONG) { refused = 1; break; }
        if (r == OCA_CHAN_COLOR_OK) set++;
    }
    CHECK(refused && set > 0 && c.n == set);
    CHECK(oca_chan_colors_encode(&c, enc, sizeof enc) < OCW_SETTING_VALUE_MAX);

    /* Malformed groups and ids are skipped, the rest kept; nothing crashes. */
    oca_chan_colors_parse(&back, NULL);
    CHECK(back.n == 0);
    oca_chan_colors_parse(&back, "");
    CHECK(back.n == 0);
    oca_chan_colors_parse(&back, "9:4;x:5;2:7,,0,abc,88;:3;1:12,12;3");
    CHECK(back.n == 3);
    CHECK(oca_chan_color_of(&back, 7) == 2 && oca_chan_color_of(&back, 88) == 2 && oca_chan_color_of(&back, 12) == 1);
    CHECK(oca_chan_color_of(&back, 4) == 0 && oca_chan_color_of(&back, 5) == 0);
}

/* The graphical client's rail as a person arranges it: the order and what is
 * shown survive the setting, and an older or newer build's value is read
 * without losing a view. */
static void test_rail_opts(void) {
    static const char *const K[] = { "home", "dms", "activity", "files", "later", "admin" };
    const size_t NK = sizeof K / sizeof K[0];
    oca_rail_opts o, b;
    char enc[OCW_SETTING_VALUE_MAX];
    oca_rail_opts_default(&o, K, NK);
    CHECK(o.n == NK);
    for (size_t i = 0; i < NK; i++) CHECK(!strcmp(o.v[i].name, K[i]) && o.v[i].shown);

    /* Reordered and partly hidden: encode then parse is the identity. */
    oca_rail_opts_parse(&o, "home,later,-dms,activity,-admin,files", K, NK);
    oca_rail_opts_encode(&o, enc, sizeof enc);
    CHECK(!strcmp(enc, "home,later,-dms,activity,-admin,files"));
    oca_rail_opts_parse(&b, enc, K, NK);
    CHECK(b.n == o.n && !memcmp(&b, &o, sizeof b));

    /* A view this build does not know is dropped; one it has that the value
     * does not name is added at the end, shown. */
    oca_rail_opts_parse(&o, "home,calls,files,-later", K, NK);
    oca_rail_opts_encode(&o, enc, sizeof enc);
    CHECK(!strcmp(enc, "home,files,-later,dms,activity,admin"));

    /* Home is first and shown whatever the value says. */
    oca_rail_opts_parse(&o, "dms,-home,files", K, NK);
    CHECK(o.n == NK && !strcmp(o.v[0].name, "home") && o.v[0].shown);
    CHECK(!strcmp(o.v[1].name, "dms") && !strcmp(o.v[2].name, "files"));

    /* Empty, NULL and malformed: the default order, all shown. */
    const char *bad[] = { NULL, "", ",,,", "nonsense", "-", "home;dms" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        oca_rail_opts_parse(&o, bad[i], K, NK);
        CHECK(o.n == NK);
        for (size_t k = 0; k < NK && k < o.n; k++) CHECK(!strcmp(o.v[k].name, K[k]) && o.v[k].shown);
    }
    /* Duplicates count once. */
    oca_rail_opts_parse(&o, "home,dms,dms,-dms", K, NK);
    CHECK(o.n == NK && o.v[1].shown && !strcmp(o.v[1].name, "dms"));

    /* Every view, hidden, fits one setting. */
    oca_rail_opts_default(&o, K, NK);
    for (uint8_t i = 0; i < o.n; i++) o.v[i].shown = 0;
    oca_rail_opts_encode(&o, enc, sizeof enc);
    CHECK(strlen(enc) > 0 && strlen(enc) < OCW_SETTING_VALUE_MAX);
    oca_rail_opts_parse(&b, enc, K, NK);
    CHECK(b.n == NK && b.v[0].shown && !b.v[1].shown);
}

/* A mute for a set time (REQ-137): the model keeps the end NOTIFY_PREFS
 * says, and clears it when a later one says none; and "until tomorrow" is one
 * pure function both clients' menus call. */
static void test_timed_mute_model(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 10; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 1; e.body = strdup("general"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_DND; oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_NOTIFY_PREF; e.channel_id = 10; e.status = 1; e.muted_until_ms = 1700000000000ull;
    oca_model_apply(&m, &e);
    const oca_channel *c = oca_model_channel(&m, 10);
    CHECK(c && c->muted == 1 && c->muted_until_ms == 1700000000000ull);
    memset(&e, 0, sizeof e); e.type = OCA_EV_DND; oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_NOTIFY_PREF; e.channel_id = 10; e.status = 0; e.muted_until_ms = 0;
    oca_model_apply(&m, &e);
    c = oca_model_channel(&m, 10);
    CHECK(c && c->muted == 0 && c->muted_until_ms == 0);
    oca_model_free(&m);

    CHECK(oca_minutes_until_local(8, 0, 9, 0, 1) == 1500);
    CHECK(oca_minutes_until_local(9, 0, 9, 0, 1) == 1440);
    CHECK(oca_minutes_until_local(23, 30, 9, 0, 1) == 570);
    CHECK(oca_minutes_until_local(8, 0, 9, 0, 0) == 60);
    CHECK(oca_minutes_until_local(9, 30, 9, 0, 0) == 1410);
}

/* One search field (REQ-080): what it searches in each view and kind of
 * conversation, and a search's scope as it begins, pages and widens, a typed
 * in: winning over it. */
static void test_search_target(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 10; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 1; e.body = strdup("general"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 20; e.status = 1; e.op = OCW_CHANNEL_KIND_DM;
    e.user_id = 2; e.body = strdup(""); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 30; e.status = 1; e.op = OCW_CHANNEL_KIND_DM;
    e.user_id = 2; e.e2e = 1; e.body = strdup(""); oca_model_apply(&m, &e); free(e.body); e.body = NULL;

    oca_search_target t;
    oca_model_search_target(&m, OCA_SV_CONVERSATION, 10, &t);
    CHECK(t.kind == OCA_ST_MESSAGES && t.scope == 10 && !strcmp(t.placeholder, "Search #general"));   /* contract: the field's words for each view are the plan's */
    oca_model_search_target(&m, OCA_SV_CONVERSATION, 20, &t);
    char dmt[128] = ""; oca_model_dm_title(&m, oca_model_channel(&m, 20), dmt, sizeof dmt);
    char want[160]; snprintf(want, sizeof want, "Search %s", dmt);
    CHECK(t.kind == OCA_ST_MESSAGES && t.scope == 20 && dmt[0] && !strcmp(t.placeholder, want));
    oca_model_search_target(&m, OCA_SV_CONVERSATION, 30, &t);           /* end to end: unscoped */
    CHECK(t.kind == OCA_ST_MESSAGES && t.scope == 0 && !strcmp(t.placeholder, "Search messages"));   /* contract: the field's words for each view are the plan's */
    oca_model_search_target(&m, OCA_SV_FILES, 10, &t);
    CHECK(t.kind == OCA_ST_FILES && t.scope == 0 && !strcmp(t.placeholder, "Search files"));   /* contract: the field's words for each view are the plan's */
    oca_model_search_target(&m, OCA_SV_PEOPLE, 0, &t);
    CHECK(t.kind == OCA_ST_PEOPLE && !strcmp(t.placeholder, "Search people"));   /* contract: the field's words for each view are the plan's */
    oca_model_search_target(&m, OCA_SV_OTHER, 10, &t);
    CHECK(t.kind == OCA_ST_MESSAGES && t.scope == 0 && !strcmp(t.placeholder, "Search messages"));   /* contract: the field's words for each view are the plan's */

    oca_model_search_begin_scoped(&m, "deploy", 20);
    CHECK(m.search_open && m.search_scope == 20);
    oca_model_search_begin_scoped(&m, "deploy in:general", 20);       /* typed in: wins */
    CHECK(m.search_scope == 0);
    oca_model_search_begin_scoped(&m, "deploy", 0);                   /* widened */
    CHECK(m.search_scope == 0);
    oca_model_search_begin_scoped(&m, "deploy", 10);
    oca_model_close_search(&m);
    CHECK(m.search_scope == 0);
    oca_model_free(&m);
}

/* The workspace's pins (pinned_channels): first, in its order, a channel once
 * even when starred too, public only; closed and opened again through the
 * options as they are stored. */
/* `o` stored and read back, each setting within the daemon's cap. */
static void sb_stored(const oca_sidebar_opts *o, oca_sidebar_opts *back) {
    char enc[4096];
    oca_sidebar_opts_defaults(back);
    for (int k = 0; k < OCA_SB_KEYS; k++) {
        if (k) oca_sidebar_ids_encode(o, k, enc, sizeof enc);
        else oca_sidebar_opts_encode(o, enc, sizeof enc);
        CHECK(strlen(enc) <= OCW_SETTING_VALUE_MAX && strlen(oca_sidebar_key(k)) <= OCW_SETTING_KEY_MAX);
        if (k) oca_sidebar_ids_parse(back, k, enc);
        else CHECK(oca_sidebar_opts_parse(back, enc) == 1);
    }
}

/* The sidebar's settings at every limit it promises: thirty-two starred, eight
 * sections of thirty-two, each name as long as it may be and each id as large as
 * an id gets. Nothing is dropped; one more is refused, and moves nothing. A value
 * from before the ids had settings of their own still reads whole. */
static void test_sidebar_limits(void) {
    oca_sidebar_opts o, back; oca_sidebar_opts_defaults(&o);
    uint64_t id = UINT64_MAX;
    for (unsigned i = 0; i < OCA_SB_STARRED_MAX; i++) CHECK(oca_sidebar_toggle_star(&o, id - i) == 1);
    for (unsigned s = 0; s < OCA_SB_CUSTOM_MAX; s++) {
        char name[OCA_SB_NAME_MAX + 8];
        snprintf(name, sizeof name, "%u-abcdefghijklmnopqrstuvwxyzabcdefgh", s);
        CHECK(oca_sidebar_section_add(&o, name) == (int)s);
        for (unsigned i = 0; i < OCA_SB_CUSTOM_IDS; i++) CHECK(oca_sidebar_assign(&o, id - 1000 * (s + 1) - i, (int)s) == 1);
        oca_sb_set_sort(&o, OCA_SB_CUSTOM_BASE + (int)s, OCA_SB_SORT_UNREAD);
    }
    o.unreads_only = o.hide_muted = o.private_apart = o.mentions_first = 1; o.folder_collapsed = 0xFFFF;
    sb_stored(&o, &back);
    CHECK(back.n_starred == OCA_SB_STARRED_MAX && !memcmp(back.starred, o.starred, sizeof o.starred) && back.n_custom == OCA_SB_CUSTOM_MAX);
    for (unsigned s = 0; s < OCA_SB_CUSTOM_MAX; s++)
        CHECK(back.custom[s].n_ids == OCA_SB_CUSTOM_IDS && !strcmp(back.custom[s].name, o.custom[s].name) &&
              !memcmp(back.custom[s].ids, o.custom[s].ids, sizeof o.custom[s].ids) && back.custom[s].sort == OCA_SB_SORT_UNREAD);
    CHECK(back.unreads_only && back.hide_muted && back.private_apart && back.mentions_first && back.folder_collapsed == 0xFFFF);
    /* One more: refused; one already in a section stays in it. */
    CHECK(oca_sidebar_toggle_star(&o, 7) == 0 && o.n_starred == OCA_SB_STARRED_MAX && !oca_sidebar_is_starred(&o, 7));
    CHECK(oca_sidebar_assign(&o, 7, 3) == 0 && oca_sidebar_section_of(&o, 7) == -1);
    CHECK(oca_sidebar_assign(&o, id - 1000, 3) == 0 && oca_sidebar_section_of(&o, id - 1000) == 0);
    /* The old form: one setting, its ids in it, in decimal. */
    oca_sidebar_opts old; oca_sidebar_opts_defaults(&old);
    CHECK(oca_sidebar_opts_parse(&old, "c:1,0,0;d:0,0,1;s:41,42;sc:1;u:Work|2,0,0|50,51,52;u:v:2|0,0,0|7") == 0);
    CHECK(old.n_starred == 2 && old.starred[1] == 42 && old.n_custom == 2 && old.custom[0].n_ids == 3 && old.custom[0].ids[2] == 52 &&
          old.custom[1].ids[0] == 7);
    sb_stored(&old, &back);                          /* and the next save writes it in the new one */
    CHECK(back.n_starred == 2 && back.custom[0].ids[2] == 52 && back.collapsed[OCA_SB_STARRED] == 1 && back.sort[OCA_SB_CHANNELS] == 1);
    /* Read from the settings a workspace sent; with none, nothing changes. */
    oca_model m; oca_model_init(&m);
    oca_sidebar_opts_load(&back, &m);
    CHECK(back.n_starred == 2);
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_SETTINGS_BEGIN; e.n_settings = 3; oca_model_apply(&m, &e);
    static const char *const KV[3][2] = { { "sidebar", "c:0,0,0;d:0,0,0;v:2;sc:0;u:Work|0,0,0|" }, { "sidebar.s", "z,10" }, { "sidebar.u1", "1y" } };
    for (int i = 0; i < 3; i++) {
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_SETTING; snprintf(e.author_name, sizeof e.author_name, "%s", KV[i][0]); e.body = strdup(KV[i][1]);
        oca_model_apply(&m, &e); free(e.body);
    }
    oca_sidebar_opts_load(&back, &m);
    CHECK(back.n_starred == 2 && back.starred[0] == 35 && back.starred[1] == 36 && back.custom[0].n_ids == 1 && back.custom[0].ids[0] == 70);
    oca_model_free(&m);
}

static void test_sidebar_pinned(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    static const struct { uint64_t id; const char *name; uint8_t pub; } C[4] = {
        { 20, "alpha", 1 }, { 21, "bravo", 1 }, { 22, "charlie", 1 }, { 23, "secret", 0 } };
    for (int i = 0; i < 4; i++) {
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_CHANNEL; e.channel_id = C[i].id; e.status = 1; e.op = OCW_CHANNEL_KIND;
        e.is_public = C[i].pub; e.body = strdup(C[i].name); e.server_time = 100 + (uint64_t)i;
        oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    }
    memset(&e, 0, sizeof e); e.type = OCA_EV_WORKSPACE_SETTINGS;
    e.body = strdup("pinned_channels\x1f" "22,23,20\x1e");   /* charlie, the private one, alpha */
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    oca_sidebar_opts o; oca_sidebar_opts_defaults(&o);
    CHECK(oca_sidebar_toggle_star(&o, 20));                       /* alpha starred and pinned */
    oca_sidebar_row rows[16];
    size_t n = oca_model_sidebar(&m, &o, rows, 16);
    /* Pinned: charlie, alpha (its order; the private one never). Then Channels: bravo, secret. */
    CHECK(n >= 3 && rows[0].is_header && rows[0].section == OCA_SB_PINNED && !strcmp(rows[0].label, "Pinned"));
    CHECK(n >= 3 && rows[1].channel_id == 22 && rows[2].channel_id == 20);
    int alpha = 0, starred_hdr = 0, secret_pinned = 0;
    for (size_t i = 0; i < n; i++) {
        if (rows[i].channel_id == 20) alpha++;
        if (rows[i].is_header && rows[i].section == OCA_SB_STARRED) starred_hdr = 1;
        if (rows[i].channel_id == 23 && rows[i].section == OCA_SB_PINNED) secret_pinned = 1;
    }
    CHECK(alpha == 1 && !starred_hdr && !secret_pinned);         /* once; Starred empty, so gone */
    /* Closed: the header alone, and so after the options are stored and read back. */
    oca_sb_set_collapsed(&o, OCA_SB_PINNED, 1);
    char enc[2048];
    oca_sidebar_opts_encode(&o, enc, sizeof enc);
    oca_sidebar_opts back; oca_sidebar_opts_defaults(&back);
    oca_sidebar_opts_parse(&back, enc);
    CHECK(oca_sb_collapsed_of(&back, OCA_SB_PINNED) == 1);
    n = oca_model_sidebar(&m, &back, rows, 16);
    CHECK(n >= 2 && rows[0].section == OCA_SB_PINNED && rows[0].is_header && !(rows[1].section == OCA_SB_PINNED && !rows[1].is_header));
    oca_model_free(&m);
}

/* A DM closed is out of the sidebar; a new message, a live thread reply or
 * CONVERSATION_CLOSED with 0 brings it back; CHANNEL_INFO, which does not say,
 * leaves it as it was. */
static int sb_has_cid(const oca_model *m, uint64_t cid) {
    oca_sidebar_opts o; oca_sidebar_opts_defaults(&o);
    oca_sidebar_row rows[16];
    size_t n = oca_model_sidebar(m, &o, rows, 16);
    for (size_t i = 0; i < n; i++) if (!rows[i].is_header && rows[i].channel_id == cid) return 1;
    return 0;
}

static void test_closed_sidebar(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);                       /* CHANNEL_LIST: closed */
    e.type = OCA_EV_CHANNEL; e.channel_id = 12; e.status = 1; e.op = OCW_CHANNEL_KIND_DM; e.user_id = 2; e.ch_closed = 1;
    oca_model_apply(&m, &e);
    CHECK(!sb_has_cid(&m, 12));
    e.ch_closed = 2;                               /* CHANNEL_INFO: unsaid, so still closed */
    oca_model_apply(&m, &e);
    CHECK(!sb_has_cid(&m, 12));
    memset(&e, 0, sizeof e);                       /* a new message */
    e.type = OCA_EV_MESSAGE; e.channel_id = 12; e.message_id = 50; e.author_id = 2; e.server_time = 500; e.body = strdup("hi");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(sb_has_cid(&m, 12));
    memset(&e, 0, sizeof e);                       /* closed from another device */
    e.type = OCA_EV_CONV_CLOSED; e.channel_id = 12; e.op = 1; oca_model_apply(&m, &e);
    CHECK(!sb_has_cid(&m, 12));
    memset(&e, 0, sizeof e);                       /* a live thread reply */
    e.type = OCA_EV_THREAD_REPLY; e.channel_id = 12; e.parent_id = 50; e.message_id = 51; e.author_id = 2; e.body = strdup("re");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    CHECK(sb_has_cid(&m, 12));
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CONV_CLOSED; e.channel_id = 12; e.op = 1; oca_model_apply(&m, &e);
    e.op = 0; oca_model_apply(&m, &e);             /* opened on another device */
    CHECK(sb_has_cid(&m, 12));
    oca_model_free(&m);
}

/* The workspace's sidebar folders (REQ-234): after the person's own sections,
 * in their number's order, each channel in the operator's order and once;
 * starred and a person's own section win; a folder with nothing of the
 * person's is not drawn; a collapsed one kept through the options' encoding. */
static void sb_chan(oca_model *m, uint64_t id, const char *name, int pub) {
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = id; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = (uint8_t)pub; e.body = strdup(name); e.server_time = 100 + id;
    oca_model_apply(m, &e); free(e.body);
}
static int sb_header_at(const oca_sidebar_row *rows, size_t n, const char *label) {
    for (size_t i = 0; i < n; i++) if (rows[i].is_header && !strcmp(rows[i].label, label)) return (int)i;
    return -1;
}
static void test_sidebar_folders(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    sb_chan(&m, 10, "builds", 1); sb_chan(&m, 11, "deploys", 1); sb_chan(&m, 12, "general", 1);
    sb_chan(&m, 13, "design", 1); sb_chan(&m, 14, "starred-one", 1); sb_chan(&m, 15, "mine", 1);
    oca_ev e; memset(&e, 0, sizeof e); e.type = OCA_EV_WORKSPACE_SETTINGS;
    /* Folder 3 before folder 7, whatever order they come in; 99 is a channel this
     * person does not have; folder 9's only channel is one too. */
    e.body = strdup("sidebar_folder_7\x1f" "Design:13\x1e" "sidebar_folder_3\x1f" "Engineering:11,99,10,14,15\x1e"
                    "sidebar_folder_9\x1f" "Elsewhere:99\x1e");
    oca_model_apply(&m, &e); free(e.body);
    oca_sidebar_opts o; oca_sidebar_opts_defaults(&o);
    CHECK(oca_sidebar_toggle_star(&o, 14) == 1);
    int mine = oca_sidebar_section_add(&o, "Mine");
    CHECK(mine >= 0 && oca_sidebar_assign(&o, 15, mine));
    oca_sidebar_row rows[32];
    size_t n = oca_model_sidebar(&m, &o, rows, 32);
    int st = sb_header_at(rows, n, "Starred"), my = sb_header_at(rows, n, "Mine");
    int en = sb_header_at(rows, n, "Engineering"), de = sb_header_at(rows, n, "Design"), ch = sb_header_at(rows, n, "Channels");
    CHECK(st >= 0 && my > st && en > my && de > en && ch > de && sb_header_at(rows, n, "Elsewhere") < 0);
    /* Engineering: deploys then builds, its own order; the starred and placed ones not in it. */
    CHECK(en >= 0 && rows[en].section_total == 2 && rows[en].section == OCA_SB_FOLDER_BASE + 0 &&
          rows[en + 1].channel_id == 11 && rows[en + 2].channel_id == 10 && rows[en + 3].is_header);
    CHECK(de >= 0 && rows[de + 1].channel_id == 13 && rows[de].section == OCA_SB_FOLDER_BASE + 1);
    /* Channels holds only what no folder does. */
    CHECK(ch >= 0 && rows[ch].section_total == 1 && rows[ch + 1].channel_id == 12);
    /* Collapsed: its header alone, and the choice kept through the options. */
    oca_sb_set_collapsed(&o, OCA_SB_FOLDER_BASE + 0, 1);
    n = oca_model_sidebar(&m, &o, rows, 32);
    en = sb_header_at(rows, n, "Engineering");
    CHECK(en >= 0 && rows[en + 1].is_header && !strcmp(rows[en + 1].label, "Design"));
    char enc[512];
    oca_sidebar_opts_encode(&o, enc, sizeof enc);
    oca_sidebar_opts o2; oca_sidebar_opts_defaults(&o2);
    oca_sidebar_opts_parse(&o2, enc);
    CHECK(oca_sb_collapsed_of(&o2, OCA_SB_FOLDER_BASE + 0) == 1 && oca_sb_collapsed_of(&o2, OCA_SB_FOLDER_BASE + 1) == 0);
    /* Read back in number order, a folder with nothing at all left out. */
    oca_sb_folder fs[OCA_SB_FOLDER_MAX];
    CHECK(oca_model_sidebar_folders(&m, fs, (int)OCA_SB_FOLDER_MAX) == 3 && fs[0].number == 3 && fs[0].n_ids == 5);
    oca_model_free(&m);
}

/* The sidebar's display options: hide muted, private channels apart, mentions
 * first; saved with the rest, and read back. */
static int sb_index(const oca_sidebar_row *rows, size_t n, const char *label, int section) {
    for (size_t i = 0; i < n; i++)
        if (!rows[i].is_header && rows[i].section == section && !strcmp(rows[i].label, label)) return (int)i;
    return -1;
}

static void test_sidebar_options(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    sb_chan(&m, 10, "zulu", 1);
    sb_chan(&m, 11, "alpha", 0);    /* private */
    sb_chan(&m, 13, "mid", 1);      /* muted */
    sb_chan(&m, 14, "beta", 1);
    oca_model_channel(&m, 13)->muted = 1;
    oca_channel *z = oca_model_channel(&m, 10);
    z->unread = 1; z->priority_unread = 1;      /* something about you in zulu */
    oca_sidebar_opts o; oca_sidebar_opts_defaults(&o);
    oca_sidebar_row rows[16];
    size_t n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(sb_index(rows, n, "alpha", OCA_SB_CHANNELS) == 1 && sb_index(rows, n, "mid", OCA_SB_CHANNELS) >= 0);
    /* Hide muted: mid gone, but kept while it is the one open. */
    o.hide_muted = 1;
    n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(sb_index(rows, n, "mid", OCA_SB_CHANNELS) < 0 && sb_index(rows, n, "zulu", OCA_SB_CHANNELS) >= 0);
    o.keep_id = 13;
    n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(sb_index(rows, n, "mid", OCA_SB_CHANNELS) >= 0);
    o.keep_id = 0; o.hide_muted = 0;
    /* Private apart: alpha under "Private channels", after Channels, before DMs. */
    o.private_apart = 1;
    n = oca_model_sidebar(&m, &o, rows, 16);
    int ph = -1, ch = -1;
    for (size_t i = 0; i < n; i++) {
        if (rows[i].is_header && rows[i].section == OCA_SB_PRIVATE) ph = (int)i;
        if (rows[i].is_header && rows[i].section == OCA_SB_CHANNELS) ch = (int)i;
    }
    CHECK(ph > ch && ch >= 0 && !strcmp(rows[ph].label, "Private channels"));
    CHECK(sb_index(rows, n, "alpha", OCA_SB_PRIVATE) == ph + 1 && sb_index(rows, n, "alpha", OCA_SB_CHANNELS) < 0);
    o.private_apart = 0;
    /* Mentions first: zulu to the top of Channels, the rest A-Z. */
    o.mentions_first = 1;
    n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(sb_index(rows, n, "zulu", OCA_SB_CHANNELS) == 1 && sb_index(rows, n, "alpha", OCA_SB_CHANNELS) == 2);
    /* Saved and read back; a string from before them reads them off. */
    o.hide_muted = 1; o.private_apart = 1; o.sort[OCA_SB_PRIVATE] = OCA_SB_SORT_RECENT;
    char enc[1024];
    oca_sidebar_opts_encode(&o, enc, sizeof enc);
    oca_sidebar_opts back; oca_sidebar_opts_defaults(&back);
    oca_sidebar_opts_parse(&back, enc);
    CHECK(back.hide_muted == 1 && back.private_apart == 1 && back.mentions_first == 1 && back.sort[OCA_SB_PRIVATE] == OCA_SB_SORT_RECENT);
    oca_sidebar_opts old; oca_sidebar_opts_defaults(&old);
    old.hide_muted = 1;
    oca_sidebar_opts_parse(&old, "c:0,0,0;d:0,0,0;ro:1");
    CHECK(old.hide_muted == 0 && old.private_apart == 0 && old.mentions_first == 0 && old.unreads_only == 1);
    oca_model_free(&m);
}

static void test_sidebar(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;

    /* Two named channels (one private), plus a DM — which has NO name on the
     * wire, the case that made DMs invisible in the Win32 sidebar. */
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 10; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 1; e.body = strdup("zulu");   e.server_time = 100; oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 11; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 0; e.body = strdup("alpha");  e.server_time = 300; oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 12; e.status = 1; e.op = OCW_CHANNEL_KIND_DM;
    e.user_id = 2; e.server_time = 200; e.count = 3; oca_model_apply(&m, &e);
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;

    oca_sidebar_opts o; oca_sidebar_opts_defaults(&o);
    oca_sidebar_row rows[16];

    /* With nothing starred there is NO Starred section at all: it is purely
     * derived, so an empty one is a row that says nothing and opens onto
     * nothing. Two headers then — Channels A-Z, and the DM titled by its peer. */
    size_t n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(n == 5);
    CHECK(rows[0].is_header && rows[0].section == OCA_SB_CHANNELS && rows[0].section_total == 2);
    CHECK(strcmp(rows[1].label, "alpha") == 0 && rows[1].is_private == 1);
    CHECK(strcmp(rows[2].label, "zulu") == 0  && rows[2].is_private == 0);
    CHECK(rows[3].is_header && rows[3].section == OCA_SB_DMS);
    CHECK(strcmp(rows[4].label, "bob") == 0 && rows[4].unread == 3);

    /* Starring lifts a conversation OUT of its section into Starred — it must appear
     * once, not twice. */
    CHECK(oca_sidebar_toggle_star(&o, 11) == 1);
    CHECK(oca_sidebar_is_starred(&o, 11) && !oca_sidebar_is_starred(&o, 12));
    n = oca_model_sidebar(&m, &o, rows, 16);
    /* ...and starring one brings the section INTO existence. */
    CHECK(n == 6);
    CHECK(rows[0].is_header && rows[0].section == OCA_SB_STARRED && rows[0].section_total == 1);
    CHECK(strcmp(rows[1].label, "alpha") == 0 && rows[1].section == OCA_SB_STARRED);
    CHECK(rows[2].is_header && rows[2].section == OCA_SB_CHANNELS);
    CHECK(strcmp(rows[3].label, "zulu") == 0);      /* alpha is gone from Channels */
    /* A DM stars too, and un-starring puts it back. */
    CHECK(oca_sidebar_toggle_star(&o, 12) == 1);
    n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(rows[0].section_total == 2);
    CHECK(oca_sidebar_toggle_star(&o, 11) == 1 && oca_sidebar_toggle_star(&o, 12) == 1);
    CHECK(o.n_starred == 0);
    n = oca_model_sidebar(&m, &o, rows, 16);
    /* Un-starring the last one takes the section away again, and the
     * conversations go back where they came from. */
    CHECK(n == 5 && rows[0].section == OCA_SB_CHANNELS);
    CHECK(strcmp(rows[1].label, "alpha") == 0);

    /* Unreads only (REQ-234's sidebar): every section keeps just what has something
     * unread — here only the DM (3 unread) — and the open conversation stays even
     * though it is read, so reading it cannot pull it out from under you. */
    o.unreads_only = 1;
    n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(n == 3);
    CHECK(rows[0].is_header && rows[0].section == OCA_SB_CHANNELS && rows[0].section_total == 2);
    CHECK(rows[1].is_header && rows[1].section == OCA_SB_DMS);
    CHECK(strcmp(rows[2].label, "bob") == 0);
    o.keep_id = 10;                                  /* zulu is open */
    n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(n == 4 && strcmp(rows[1].label, "zulu") == 0);
    {   /* Muted, its unread is none, as its badge says: counted before the mute
         * was known, it still leaves Unreads only and "next unread". */
        oca_channel *dm = oca_model_channel(&m, 12);
        CHECK(dm && dm->unread == 3);
        if (dm) dm->muted = 1;
        o.keep_id = 0;
        n = oca_model_sidebar(&m, &o, rows, 16);
        int has_bob = 0;
        for (size_t i = 0; i < n; i++) has_bob |= !rows[i].is_header && !strcmp(rows[i].label, "bob");
        CHECK(!has_bob);
        o.unreads_only = 0;
        n = oca_model_sidebar(&m, &o, rows, 16);
        for (size_t i = 0; i < n; i++) if (!rows[i].is_header && !strcmp(rows[i].label, "bob")) CHECK(rows[i].unread == 0);
        o.unreads_only = 1; o.keep_id = 10;
        if (dm) dm->muted = 0;
    }
    {   /* It persists, and an older setting without it reads as off. */
        char enc[512]; oca_sidebar_opts_encode(&o, enc, sizeof enc);
        CHECK(strstr(enc, ";ro:1") != NULL);
        oca_sidebar_opts back; oca_sidebar_opts_defaults(&back);
        oca_sidebar_opts_parse(&back, enc);
        CHECK(back.unreads_only == 1 && back.keep_id == 0);
        oca_sidebar_opts old; oca_sidebar_opts_defaults(&old);
        old.unreads_only = 1;
        oca_sidebar_opts_parse(&old, "c:0,0,0;d:0,0,0");
        CHECK(old.unreads_only == 0);
        /* A custom section NAMED with the key must not switch it on. */
        oca_sidebar_opts named; oca_sidebar_opts_defaults(&named);
        oca_sidebar_opts_parse(&named, "c:0,0,0;d:0,0,0;sc:0;u:x;ro:1|0,0,0|");
        CHECK(named.unreads_only == 0);
    }
    o.unreads_only = 0; o.keep_id = 0;

    /* Recency uses the server-reported last_message_at: alpha(300) before zulu(100). */
    o.sort[OCA_SB_CHANNELS] = OCA_SB_SORT_RECENT;
    n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(strcmp(rows[1].label, "alpha") == 0 && strcmp(rows[2].label, "zulu") == 0);

    /* Collapsing keeps the header (so it can be reopened) and drops the children. */
    o.collapsed[OCA_SB_CHANNELS] = 1;
    n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(n == 3 && rows[0].is_header && rows[0].section_total == 2);
    o.collapsed[OCA_SB_CHANNELS] = 0;

    /* Unread-only hides the read channels but keeps the unread DM. */
    o.filter[OCA_SB_CHANNELS] = OCA_SB_FILTER_UNREAD;
    n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(n == 3 && rows[1].is_header && strcmp(rows[2].label, "bob") == 0);
    o.filter[OCA_SB_CHANNELS] = OCA_SB_FILTER_ALL;

    /* Find matches the rendered LABEL, so a DM (which has no name) is findable. */
    snprintf(o.find, sizeof o.find, "bo");
    n = oca_model_sidebar(&m, &o, rows, 16);
    CHECK(n == 3 && strcmp(rows[2].label, "bob") == 0);
    o.find[0] = '\0';

    /* Options round-trip through the settings bucket (ARCH-88: no local file). */
    o.sort[OCA_SB_DMS] = OCA_SB_SORT_UNREAD; o.collapsed[OCA_SB_DMS] = 1;
    CHECK(oca_sidebar_toggle_star(&o, 11) == 1);
    CHECK(oca_sidebar_toggle_star(&o, 12) == 1);
    o.collapsed[OCA_SB_STARRED] = 1;
    oca_sidebar_opts p2; sb_stored(&o, &p2);
    CHECK(p2.sort[OCA_SB_DMS] == OCA_SB_SORT_UNREAD && p2.collapsed[OCA_SB_DMS] == 1);
    CHECK(p2.sort[OCA_SB_CHANNELS] == OCA_SB_SORT_RECENT);
    /* The starred set survives the round trip, in order, with its collapse. */
    CHECK(p2.n_starred == 2 && p2.starred[0] == 11 && p2.starred[1] == 12);
    CHECK(p2.collapsed[OCA_SB_STARRED] == 1);
    /* And a bucket written by an OLDER client (no ";s:" suffix) still parses, with
     * no stars — the suffix is optional by design. */
    oca_sidebar_opts p3; oca_sidebar_opts_defaults(&p3);
    oca_sidebar_opts_parse(&p3, "c:1,0,0;d:2,0,1");
    CHECK(p3.n_starred == 0 && p3.sort[OCA_SB_DMS] == OCA_SB_SORT_UNREAD);
    CHECK(p3.n_custom == 0);

    /* ---- user-defined sections (the other half of REQ-234) ---------- */
    oca_sidebar_opts u; oca_sidebar_opts_defaults(&u);
    int work = oca_sidebar_section_add(&u, "Work");
    CHECK(work == 0 && u.n_custom == 1);

    /* A named section sits where Starred would be (nothing is starred here, so
     * that section is absent) and above Channels, and a conversation in it is
     * REMOVED from Channels — the same appear-once rule Starred follows. A custom
     * section, unlike Starred, stays visible when empty: somebody made it, and
     * hiding it would leave no way to manage or remove it. */
    CHECK(oca_sidebar_assign(&u, 10, work) == 1);         /* zulu */
    CHECK(oca_sidebar_section_of(&u, 10) == work);
    n = oca_model_sidebar(&m, &u, rows, 16);
    CHECK(n == 6);
    CHECK(rows[0].is_header && rows[0].section == OCA_SB_CUSTOM_BASE);
    CHECK(strcmp(rows[0].label, "Work") == 0 && rows[0].section_total == 1);
    CHECK(strcmp(rows[1].label, "zulu") == 0 && rows[1].section == OCA_SB_CUSTOM_BASE);
    CHECK(rows[2].is_header && rows[2].section == OCA_SB_CHANNELS && rows[2].section_total == 1);
    CHECK(strcmp(rows[3].label, "alpha") == 0);           /* zulu is gone from here */

    /* At most one section: assigning again MOVES rather than duplicating. */
    int later = oca_sidebar_section_add(&u, "Later");
    CHECK(later == 1);
    CHECK(oca_sidebar_assign(&u, 10, later) == 1);
    CHECK(oca_sidebar_section_of(&u, 10) == later);
    CHECK(u.custom[work].n_ids == 0 && u.custom[later].n_ids == 1);

    /* Starred WINS over a custom section: two lift-it-out rules need a precedence,
     * and a conversation in both must still appear exactly once. */
    CHECK(oca_sidebar_toggle_star(&u, 10) == 1);
    n = oca_model_sidebar(&m, &u, rows, 16);
    CHECK(rows[0].section_total == 1);                    /* in Starred */
    {
        int seen = 0;
        for (size_t i = 0; i < n; i++)
            if (!rows[i].is_header && rows[i].channel_id == 10) seen++;
        CHECK(seen == 1);
    }
    CHECK(oca_sidebar_toggle_star(&u, 10) == 1);           /* back to Later */

    /* Per-section sort/filter/collapse work through the accessors, which is what a
     * frontend must use: a custom section's number is past the end of the built-in
     * arrays, and indexing them directly would read off the end. */
    CHECK(oca_sb_custom_index(OCA_SB_CUSTOM_BASE + 1) == 1);
    CHECK(oca_sb_custom_index(OCA_SB_CHANNELS) == -1);
    oca_sb_set_collapsed(&u, OCA_SB_CUSTOM_BASE + later, 1);
    CHECK(oca_sb_collapsed_of(&u, OCA_SB_CUSTOM_BASE + later) == 1);
    n = oca_model_sidebar(&m, &u, rows, 16);
    CHECK(rows[2].is_header);                             /* its child is hidden */
    oca_sb_set_collapsed(&u, OCA_SB_CUSTOM_BASE + later, 0);
    oca_sb_set_sort(&u, OCA_SB_CUSTOM_BASE + later, OCA_SB_SORT_RECENT);
    CHECK(oca_sb_sort_of(&u, OCA_SB_CUSTOM_BASE + later) == OCA_SB_SORT_RECENT);
    CHECK(u.sort[OCA_SB_CHANNELS] == OCA_SB_SORT_AZ);       /* did not touch a built-in */

    /* The name is sanitised, because it round-trips through ONE flat setting string
     * and the separators cannot survive inside it. Stripped, not rejected: the user
     * asked for a section and should get one. */
    int odd = oca_sidebar_section_add(&u, "A;b:c,d|e ");
    CHECK(odd == 2 && strcmp(u.custom[odd].name, "Abcde") == 0);
    CHECK(oca_sidebar_section_add(&u, ";;;") == -1);       /* nothing left = no section */
    CHECK(oca_sidebar_section_add(&u, "") == -1);

    /* Round-trip, with the ids and each section's own sort/filter/collapse. */
    oca_sidebar_opts p4; sb_stored(&u, &p4);
    CHECK(p4.n_custom == 3);
    CHECK(strcmp(p4.custom[0].name, "Work") == 0);
    CHECK(strcmp(p4.custom[1].name, "Later") == 0);
    CHECK(strcmp(p4.custom[2].name, "Abcde") == 0);
    CHECK(p4.custom[1].n_ids == 1 && p4.custom[1].ids[0] == 10);
    CHECK(oca_sb_sort_of(&p4, OCA_SB_CUSTOM_BASE + 1) == OCA_SB_SORT_RECENT);
    CHECK(oca_sidebar_section_of(&p4, 10) == 1);

    /* Removing a section returns its conversations to Channels rather than losing
     * them: a section is a view, not a container. */
    oca_sidebar_section_remove(&p4, 1);
    CHECK(p4.n_custom == 2 && oca_sidebar_section_of(&p4, 10) == -1);
    CHECK(strcmp(p4.custom[1].name, "Abcde") == 0);       /* the list closed up */
    n = oca_model_sidebar(&m, &p4, rows, 16);
    {
        int in_channels = 0;
        for (size_t i = 0; i < n; i++)
            if (!rows[i].is_header && rows[i].channel_id == 10 &&
                rows[i].section == OCA_SB_CHANNELS) in_channels = 1;
        CHECK(in_channels);
    }

    /* Rename keeps the members; an empty rename is refused rather than leaving an
     * unclickable header. */
    oca_sidebar_section_rename(&p4, 0, "Projects");
    CHECK(strcmp(p4.custom[0].name, "Projects") == 0);
    oca_sidebar_section_rename(&p4, 0, ";");
    CHECK(strcmp(p4.custom[0].name, "Projects") == 0);

    /* The cap refuses rather than evicting, like the starred list. */
    oca_sidebar_opts f2; oca_sidebar_opts_defaults(&f2);
    for (unsigned i = 0; i < OCA_SB_CUSTOM_MAX; i++) {
        char nm[16]; snprintf(nm, sizeof nm, "s%u", i);
        CHECK(oca_sidebar_section_add(&f2, nm) == (int)i);
    }
    CHECK(oca_sidebar_section_add(&f2, "one more") == -1);
    CHECK(f2.n_custom == (int)OCA_SB_CUSTOM_MAX);

    /* "Active only" and a GROUP DM (REQ-056). A group has no single peer, so the 1:1
     * test — "is peer_id online" — read peer 0 as offline and hid every group. The
     * rule for a group is "is ANYONE in it around", which is what the filter means. */
    {
        oca_ev ge; memset(&ge, 0, sizeof ge);
        ge.type = OCA_EV_CHANNEL; ge.channel_id = 13; ge.status = 1; ge.op = OCW_CHANNEL_KIND_DM;
        ge.n_peers = 3; ge.peers[0] = 1; ge.peers[1] = 2; ge.peers[2] = 3;
        oca_model_apply(&m, &ge);
        memset(&ge, 0, sizeof ge);
        ge.type = OCA_EV_USER; ge.user_id = 3; ge.body = strdup("carol"); oca_model_apply(&m, &ge); free(ge.body); ge.body = NULL;

        oca_sidebar_opts a2; oca_sidebar_opts_defaults(&a2);
        a2.filter[OCA_SB_DMS] = OCA_SB_FILTER_ACTIVE;
        oca_sidebar_row ar[16];
        size_t an = oca_model_sidebar(&m, &a2, ar, 16);
        int saw_group = 0;
        for (size_t i = 0; i < an; i++)
            if (!ar[i].is_header && ar[i].channel_id == 13) saw_group = 1;
        CHECK(!saw_group);                       /* nobody in it is online yet */

        memset(&ge, 0, sizeof ge);
        ge.type = OCA_EV_PRESENCE; ge.user_id = 3; ge.status = OCW_PRESENCE_ONLINE;
        oca_model_apply(&m, &ge);
        m.authed = true;                         /* presence means something only while connected */
        an = oca_model_sidebar(&m, &a2, ar, 16);
        saw_group = 0;
        for (size_t i = 0; i < an; i++)
            if (!ar[i].is_header && ar[i].channel_id == 13) saw_group = 1;
        CHECK(saw_group);                        /* carol is around, so the group is */
    }


    oca_model_free(&m);
}

/* The `.well-known` document (REQ-010) and what counts as malformed (REQ-011).
 * The PARSE is the whole of what can be tested without a web server, and it is
 * where the distinction lives: a document that is absent, or served by something
 * that is not a workspace, is "no metadata"; one that is present and wrong is a
 * failure with its own name. */
/* What's new: the control plane's notes for a build, read from its answer --
 * every refusal leaving nothing half-read. */
static void test_releasenotes(void) {
    static oca_releasenotes rn;
    const char *ok =
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nAccess-Control-Allow-Origin: *\r\n\r\n"
        "{\"release\":16,\"build_id\":\"abc1234\",\"published_at\":\"2026-11-11T09:30:00+00:00\","
        "\"sections\":[{\"title\":\"New\",\"items\":[{\"title\":\"Calls show how they work\","
        "\"url\":\"https://openchime.io/docs/calls\"},{\"title\":\"Caf\\u00e9 \\\"quoted\\\"\","
        "\"url\":\"javascript:alert(1)\"}]},{\"title\":\"Fixed\",\"items\":[{\"title\":\"A fix\",\"url\":\"\"}]}]}";
    CHECK(oca_releasenotes_read_response(ok, strlen(ok), &rn) == OCA_RN_OK);
    CHECK(rn.release == 16 && rn.n_sections == 2);
    /* contract: the date as published, the titles as the control plane wrote them */
    CHECK(strcmp(rn.date, "2026-11-11") == 0);
    CHECK(rn.sections[0].n_items == 2 && rn.sections[1].n_items == 1);
    /* contract: the control plane's section and item titles, unescaped */
    CHECK(strcmp(rn.sections[0].title, "New") == 0 && strcmp(rn.sections[0].items[1].title, "Caf\xC3\xA9 \"quoted\"") == 0);
    CHECK(strncmp(rn.sections[0].items[0].url, "https://", 8) == 0);
    CHECK(rn.sections[0].items[1].url[0] == '\0');                 /* not https: no link */

    const char *nf = "HTTP/1.1 404 Not Found\r\n\r\n{\"error\":\"not found\"}";
    CHECK(oca_releasenotes_read_response(nf, strlen(nf), &rn) == OCA_RN_NOT_RELEASE && rn.n_sections == 0);
    const char *err = "HTTP/1.1 500 Internal\r\n\r\noops";
    CHECK(oca_releasenotes_read_response(err, strlen(err), &rn) == OCA_RN_FAILED);
    const char *cut = "HTTP/1.1 200 OK\r\n\r\n{\"release\":16,\"sections\":[{\"title\":\"New\",\"it";
    CHECK(oca_releasenotes_read_response(cut, strlen(cut), &rn) == OCA_RN_FAILED && rn.n_sections == 0);
    const char *wrong = "HTTP/1.1 200 OK\r\n\r\n{\"release\":\"sixteen\",\"sections\":[]}";
    CHECK(oca_releasenotes_read_response(wrong, strlen(wrong), &rn) == OCA_RN_FAILED);
    const char *noheads = "HTTP/1.1 200 OK\r\nContent-Type: application/json";
    CHECK(oca_releasenotes_read_response(noheads, strlen(noheads), &rn) == OCA_RN_FAILED);
    CHECK(oca_releasenotes_read_response("garbage", 7, &rn) == OCA_RN_FAILED);
    /* More items than the room holds: refused, never read past the room. */
    {
        static char big[64 * 1024];
        int o = snprintf(big, sizeof big, "{\"release\":3,\"sections\":[{\"title\":\"New\",\"items\":[");
        for (int i = 0; i < OCA_RN_ITEMS + 5; i++)
            o += snprintf(big + o, sizeof big - (size_t)o, "%s{\"title\":\"t%d\"}", i ? "," : "", i);
        o += snprintf(big + o, sizeof big - (size_t)o, "]}]}");
        CHECK(oca_releasenotes_read(200, big, (size_t)o, &rn) == OCA_RN_FAILED && rn.n_sections == 0);
    }
    /* A title past its room: refused rather than cut. */
    {
        static char longt[OCA_RN_TEXT + 200];
        int o = snprintf(longt, sizeof longt, "{\"release\":3,\"sections\":[{\"title\":\"");
        memset(longt + o, 'a', OCA_RN_TEXT + 10);
        o += OCA_RN_TEXT + 10;
        o += snprintf(longt + o, sizeof longt - (size_t)o, "\",\"items\":[]}]}");
        CHECK(oca_releasenotes_read(200, longt, (size_t)o, &rn) == OCA_RN_FAILED);
    }
    /* A browser's answer: status and body apart. */
    const char *body = "{\"release\":2,\"sections\":[]}";
    CHECK(oca_releasenotes_read(200, body, strlen(body), &rn) == OCA_RN_OK && rn.release == 2 && rn.n_sections == 0);
    CHECK(oca_releasenotes_read(0, "", 0, &rn) == OCA_RN_FAILED);
    /* Which builds are asked about: never a source build. */
    CHECK(!oca_releasenotes_askable("dev") && !oca_releasenotes_askable("") && !oca_releasenotes_askable("a/b"));
    CHECK(oca_releasenotes_askable("abc1234"));
}

static void test_wellknown_parse(void) {
    oca_wellknown wk;

    /* What a workspace publishes: a port, and the fingerprint ARCH-10 allows. */
    const char *full = "{\"port\": 9443, \"fingerprint\": \"AA:BB:CC\"}";
    CHECK(oca_wellknown_parse(full, strlen(full), &wk) == OCA_WK_OK);
    CHECK(wk.port == 9443 && strcmp(wk.fingerprint, "AA:BB:CC") == 0);

    /* Either field alone, and neither: the document is optional, so every field
     * in it is too. An empty object is valid and says nothing. */
    const char *just_port = "{\"port\":8443}";
    CHECK(oca_wellknown_parse(just_port, strlen(just_port), &wk) == OCA_WK_OK);
    CHECK(wk.port == 8443 && wk.fingerprint[0] == '\0');
    const char *just_fp = "{\"fingerprint\":\"beef\"}";
    CHECK(oca_wellknown_parse(just_fp, strlen(just_fp), &wk) == OCA_WK_OK);
    CHECK(wk.port == 0 && strcmp(wk.fingerprint, "beef") == 0);
    CHECK(oca_wellknown_parse("{}", 2, &wk) == OCA_WK_OK && wk.port == 0);

    /* Unknown keys are ignored -- a newer daemon may publish more than this
     * client reads -- including whole nested values, whose own keys must not be
     * mistaken for the document's. */
    const char *extra =
        "{\"nope\":{\"port\":1},\"list\":[1,2,3],\"port\":7000,\"later\":\"x\"}";
    CHECK(oca_wellknown_parse(extra, strlen(extra), &wk) == OCA_WK_OK);
    CHECK(wk.port == 7000);

    /* Malformed (REQ-011): not JSON, not an object, and a key we DO know
     * carrying the wrong type or an impossible value. The last is the one that
     * matters -- silently ignoring it would connect to the wrong port. */
    CHECK(oca_wellknown_parse("", 0, &wk) == OCA_WK_MALFORMED);
    CHECK(oca_wellknown_parse("not json", 8, &wk) == OCA_WK_MALFORMED);
    CHECK(oca_wellknown_parse("[1,2]", 5, &wk) == OCA_WK_MALFORMED);
    CHECK(oca_wellknown_parse("{\"port\":", 8, &wk) == OCA_WK_MALFORMED);   /* truncated */
    const char *bad_type = "{\"port\":\"8443\"}";
    CHECK(oca_wellknown_parse(bad_type, strlen(bad_type), &wk) == OCA_WK_MALFORMED);
    const char *bad_fp = "{\"fingerprint\":443}";
    CHECK(oca_wellknown_parse(bad_fp, strlen(bad_fp), &wk) == OCA_WK_MALFORMED);
    const char *zero = "{\"port\":0}";
    CHECK(oca_wellknown_parse(zero, strlen(zero), &wk) == OCA_WK_MALFORMED);
    const char *huge = "{\"port\":70000}";
    CHECK(oca_wellknown_parse(huge, strlen(huge), &wk) == OCA_WK_MALFORMED);
    const char *neg = "{\"port\":-1}";
    CHECK(oca_wellknown_parse(neg, strlen(neg), &wk) == OCA_WK_MALFORMED);

    /* Shape, not just types: a document that ends and then continues, one whose
     * pairs are not separated, and one missing its colon are each malformed. A
     * parser that stops at the first '}' would accept the first of these and
     * read only the part before whatever else was appended to it. */
    {
        const char *trailing = "{\"port\":8443} and then some";
        CHECK(oca_wellknown_parse(trailing, strlen(trailing), &wk) == OCA_WK_MALFORMED);
        const char *two_docs = "{\"port\":8443}{\"port\":9}";
        CHECK(oca_wellknown_parse(two_docs, strlen(two_docs), &wk) == OCA_WK_MALFORMED);
        const char *no_comma = "{\"port\":8443 \"fingerprint\":\"a\"}";
        CHECK(oca_wellknown_parse(no_comma, strlen(no_comma), &wk) == OCA_WK_MALFORMED);
        const char *dangling = "{\"port\":8443,}";
        CHECK(oca_wellknown_parse(dangling, strlen(dangling), &wk) == OCA_WK_MALFORMED);
        const char *no_colon = "{\"port\" 8443}";
        CHECK(oca_wellknown_parse(no_colon, strlen(no_colon), &wk) == OCA_WK_MALFORMED);
        const char *unterminated = "{\"fingerprint\":\"abc}";
        CHECK(oca_wellknown_parse(unterminated, strlen(unterminated), &wk) == OCA_WK_MALFORMED);
        /* An escape is refused rather than half-understood: nothing this
         * document carries needs one. */
        const char *escaped = "{\"fingerprint\":\"a\\\\b\"}";
        CHECK(oca_wellknown_parse(escaped, strlen(escaped), &wk) == OCA_WK_MALFORMED);
        /* Whitespace around every part is ordinary JSON, and is accepted. */
        const char *spaced = "  {  \"port\" : 8443 ,  \"fingerprint\" : \"aa\"  }  ";
        CHECK(oca_wellknown_parse(spaced, strlen(spaced), &wk) == OCA_WK_OK);
        CHECK(wk.port == 8443 && strcmp(wk.fingerprint, "aa") == 0);
    }

    /* A fingerprint longer than we hold is refused rather than truncated: half
     * a fingerprint is not a weaker check, it is a different one. */
    {
        char big[OCA_WK_FP_MAX + 64];
        int at = snprintf(big, sizeof big, "{\"fingerprint\":\"");
        memset(big + at, 'a', OCA_WK_FP_MAX);
        snprintf(big + at + OCA_WK_FP_MAX, sizeof big - at - OCA_WK_FP_MAX, "\"}");
        CHECK(oca_wellknown_parse(big, strlen(big), &wk) == OCA_WK_MALFORMED);
    }

    /* From a whole HTTP response, which is what the fetch actually holds. The
     * status decides between "no document" and "a document that is wrong", and
     * only a 200 can be the second. */
    {
        const char *ok200 =
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n\r\n{\"port\":9443}";
        CHECK(oca_wellknown_read_response(ok200, strlen(ok200), &wk) == OCA_WK_OK);
        CHECK(wk.port == 9443);

        const char *ten = "HTTP/1.0 200 OK\r\n\r\n{\"port\":7}";
        CHECK(oca_wellknown_read_response(ten, strlen(ten), &wk) == OCA_WK_OK && wk.port == 7);

        const char *notfound = "HTTP/1.1 404 Not Found\r\n\r\n<html>nope</html>";
        CHECK(oca_wellknown_read_response(notfound, strlen(notfound), &wk) == OCA_WK_NONE);
        const char *moved = "HTTP/1.1 301 Moved\r\nLocation: /x\r\n\r\n";
        CHECK(oca_wellknown_read_response(moved, strlen(moved), &wk) == OCA_WK_NONE);
        const char *garbage = "not an http response at all";
        CHECK(oca_wellknown_read_response(garbage, strlen(garbage), &wk) == OCA_WK_NONE);

        /* A 200 that is not the document IS the distinct failure: the workspace
         * served something at this path and it is not this. */
        const char *html200 = "HTTP/1.1 200 OK\r\n\r\n<html>hello</html>";
        CHECK(oca_wellknown_read_response(html200, strlen(html200), &wk) == OCA_WK_MALFORMED);
        const char *empty200 = "HTTP/1.1 200 OK\r\n\r\n";
        CHECK(oca_wellknown_read_response(empty200, strlen(empty200), &wk) == OCA_WK_MALFORMED);
        const char *headersonly = "HTTP/1.1 200 OK\r\nContent-Type: text/plain";
        CHECK(oca_wellknown_read_response(headersonly, strlen(headersonly), &wk) == OCA_WK_MALFORMED);
    }

    /* The fingerprint as bytes (ARCH-10). Anything that is not exactly 32 bytes
     * of hex is refused, because a pin half-read is a different check, not a
     * weaker one. */
    {
        unsigned char b[32];
        const char *plain = "00112233445566778899aabbccddeeff"
                            "00112233445566778899aabbccddeeff";
        CHECK(oca_wellknown_fingerprint_bytes(plain, b) == 0);
        CHECK(b[0] == 0x00 && b[1] == 0x11 && b[31] == 0xff);
        /* The colons people paste, and upper case, are the same fingerprint. */
        char colons[128]; int at = 0;
        for (int i = 0; i < 32; i++)
            at += snprintf(colons + at, sizeof colons - at, i ? ":%02X" : "%02X", b[i]);
        unsigned char c2[32];
        CHECK(oca_wellknown_fingerprint_bytes(colons, c2) == 0);
        CHECK(memcmp(b, c2, 32) == 0);

        CHECK(oca_wellknown_fingerprint_bytes("", b) == -1);
        CHECK(oca_wellknown_fingerprint_bytes("nothex", b) == -1);
        CHECK(oca_wellknown_fingerprint_bytes("00112233", b) == -1);          /* too short */
        {
            char toolong[200];
            snprintf(toolong, sizeof toolong, "%s00", plain);                /* too long */
            CHECK(oca_wellknown_fingerprint_bytes(toolong, b) == -1);
        }
        {
            char odd[80];
            snprintf(odd, sizeof odd, "%.63s", plain);                       /* odd digit */
            CHECK(oca_wellknown_fingerprint_bytes(odd, b) == -1);
        }
        CHECK(oca_wellknown_fingerprint_bytes(NULL, b) == -1);
    }

    /* Bigger than any discovery document: refused without parsing it. */
    {
        static char flood[OCA_WK_MAX + 32];
        memset(flood, ' ', sizeof flood);
        flood[0] = '{'; flood[sizeof flood - 1] = '}';
        CHECK(oca_wellknown_parse(flood, sizeof flood, &wk) == OCA_WK_MALFORMED);
    }
}

/* The names this test's resolver knows: localhost alone; how often it was asked. */
static int g_names_asked;
static int resolves_localhost(void *ctx, const char *domain) {
    (void)ctx;
    g_names_asked++;
    return strcmp(domain, "localhost") == 0;
}

/* An address is used as given, before anything else: IPv4 or IPv6, bracketed
 * or bare, with or without a port -- and none of them makes an SRV query, a DNS
 * lookup or a `.well-known` request, which is what an air-gapped network needs.
 * Counted (oca_resolve_counts), not inferred. */
static void test_resolve_literals(void) {
    static const struct { const char *typed, *host, *domain; int port; } OK[] = {
        { "10.0.0.5",                  "10.0.0.5",        "10.0.0.5",          443 },
        { "10.0.0.5:9640",             "10.0.0.5",        "10.0.0.5",         9640 },
        { "https://10.0.0.5:9640/x",   "10.0.0.5",        "10.0.0.5",         9640 },
        { "[2001:DB8::10]",            "2001:db8::10",    "[2001:db8::10]",    443 },
        { "[2001:db8::10]:9640",       "2001:db8::10",    "[2001:db8::10]",   9640 },
        { "2001:db8::10",              "2001:db8::10",    "[2001:db8::10]",    443 },
        { "::1",                       "::1",             "[::1]",             443 },
        { "[::1]:9000",                "::1",             "[::1]",            9000 },
        { "[0:0:0:0:0:0:0:1]:9000",    "::1",             "[::1]",            9000 },
        { "fe80::1%eth0",              "fe80::1%eth0",    "[fe80::1%eth0]",    443 },
        { "[fe80::1%eth0]:9000",       "fe80::1%eth0",    "[fe80::1%eth0]",   9000 },
        { "openchime://[::1]:9443/c",  "::1",             "[::1]",            9443 },
    };
    for (size_t i = 0; i < sizeof OK / sizeof OK[0]; i++) {
        unsigned srv0, dns0, wk0, srv1, dns1, wk1;
        oca_resolve_counts(&srv0, &dns0, &wk0);
        oca_endpoint ep; memset(&ep, 0, sizeof ep);
        oca_resolve_status st = oca_resolve(OK[i].typed, "openchime.test", &ep);
        oca_resolve_counts(&srv1, &dns1, &wk1);
        int ok = st == OCA_RESOLVE_OK && strcmp(ep.host, OK[i].host) == 0 &&
                 strcmp(ep.domain, OK[i].domain) == 0 && ep.port == OK[i].port;
        if (!ok) printf("  resolve(%s) = %d host=%s domain=%s port=%d\n", OK[i].typed, (int)st,
                        ep.host, ep.domain, ep.port);
        CHECK(ok);
        /* Nothing asked of anyone but the address itself. */
        CHECK(srv1 == srv0 && dns1 == dns0 && wk1 == wk0);
    }
    /* Malformed addresses are refused, never guessed at or suffixed. */
    static const char *const BAD[] = {
        "[::1", "[::1]x", "[::1]:0", "[::1]:99999", "[::1]:", "[10.0.0.5]", "[]",
        "10.0.0.5:0", "10.0.0.5:99999", "fe80::1%", "[chat.acme.com]",
    };
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) {
        oca_endpoint ep;
        oca_resolve_status st = oca_resolve(BAD[i], "openchime.test", &ep);
        if (st != OCA_RESOLVE_BAD_WORKSPACE) printf("  resolve(%s) = %d, want BAD_WORKSPACE\n", BAD[i], (int)st);
        CHECK(st == OCA_RESOLVE_BAD_WORKSPACE);
    }
    /* A name is still a name: looked up -- by this test's own resolver, which
     * knows it -- and counted, so the counters count. */
    oca_resolver names = { NULL, resolves_localhost, NULL };
    oca_resolve_set_resolver(&names);
    unsigned dns0, dns1;
    oca_resolve_counts(NULL, &dns0, NULL);
    g_names_asked = 0;
    oca_endpoint ep;
    CHECK(oca_resolve("localhost:9", NULL, &ep) == OCA_RESOLVE_OK && strcmp(ep.host, "localhost") == 0 && ep.port == 9);
    oca_resolve_counts(NULL, &dns1, NULL);
    CHECK(dns1 == dns0 + 1 && g_names_asked == 1);
    oca_resolve_set_resolver(NULL);

    /* host:port as text: IPv6 bracketed, everything else exactly as it was. */
    static const struct { const char *host; int port; const char *want; } HP[] = {
        { "10.0.0.5", 9640, "10.0.0.5:9640" }, { "chat.acme.com", 443, "chat.acme.com:443" },
        { "2001:db8::10", 9640, "[2001:db8::10]:9640" }, { "::1", 1, "[::1]:1" },
    };
    for (size_t i = 0; i < sizeof HP / sizeof HP[0]; i++) {
        char out[64];
        CHECK(oca_hostport(HP[i].host, HP[i].port, out, sizeof out) == 0 && strcmp(out, HP[i].want) == 0);
    }
    /* This machine, in any spelling. */
    static const struct { const char *h; int lo; } LB[] = {
        { "localhost", 1 }, { "LocalHost", 1 }, { "127.0.0.1", 1 }, { "127.5.6.7", 1 },
        { "::1", 1 }, { "[::1]", 1 }, { "0:0:0:0:0:0:0:1", 1 }, { "::ffff:127.0.0.1", 1 },
        { "10.0.0.5", 0 }, { "::2", 0 }, { "::ffff:10.0.0.1", 0 }, { "localhost.acme.com", 0 },
        { "128.0.0.1", 0 }, { "", 0 },
    };
    for (size_t i = 0; i < sizeof LB / sizeof LB[0]; i++) {
        if (oca_addr_is_loopback(LB[i].h) != LB[i].lo) printf("  loopback(%s) != %d\n", LB[i].h, LB[i].lo);
        CHECK(oca_addr_is_loopback(LB[i].h) == LB[i].lo);
    }
}

static void test_resolve(void) {
    char d[256];
    /* The suffix hint goes beside a bare name, or nothing typed yet -- and beside
     * nothing that already names a host or a port. */
    {
        static const struct { const char *t; int want; } SUF[] = {
            { "", 1 }, { "acme", 1 }, { "acme-eu", 1 }, { "localhost-eu", 1 },
            { "172.24.206.100:8551", 0 }, { "172.24.206.100", 0 }, { "127.0.0.1", 0 },
            { "[::1]:8443", 0 }, { "::1", 0 }, { "acme:8443", 0 }, { "chat.acme.com", 0 },
            { "acme.", 0 }, { "localhost", 0 }, { "LocalHost", 0 }, { "localhost:8443", 0 },
            { "openchime://acme", 0 }, { "acme/x", 0 },
        };
        for (size_t i = 0; i < sizeof SUF / sizeof SUF[0]; i++) {
            if (oca_workspace_takes_suffix(SUF[i].t, "openchime.example") != SUF[i].want)
                printf("  takes_suffix(%s) != %d\n", SUF[i].t, SUF[i].want);
            CHECK(oca_workspace_takes_suffix(SUF[i].t, "openchime.example") == SUF[i].want);
        }
        CHECK(oca_workspace_takes_suffix("acme", "") == 0);
        CHECK(oca_workspace_takes_suffix("acme", NULL) == 0);
    }
    /* Bare name gets the suffix; a dotted name passes through; no suffix = as-is. */
    CHECK(oca_resolve_domain("acme", "openchime.example", d, sizeof d) == 0 &&
          strcmp(d, "acme.openchime.example") == 0);
    CHECK(oca_resolve_domain("chat.acme.com", "openchime.example", d, sizeof d) == 0 &&
          strcmp(d, "chat.acme.com") == 0);
    CHECK(oca_resolve_domain("acme", NULL, d, sizeof d) == 0 && strcmp(d, "acme") == 0);
    /* `localhost` is a host, not an org shorthand: suffixing it gave
     * "localhost.openchime.example", which resolves nowhere — so the address a
     * developer reaches for first was the one address that could not work. */
    CHECK(oca_resolve_domain("localhost", "openchime.example", d, sizeof d) == 0 &&
          strcmp(d, "localhost") == 0);
    CHECK(oca_resolve_domain("localhost:8443", "openchime.example", d, sizeof d) == 0 &&
          strcmp(d, "localhost") == 0);
    CHECK(oca_resolve_domain("LocalHost.", "openchime.example", d, sizeof d) == 0 &&
          strcmp(d, "localhost") == 0);
    /* A name that merely starts that way is still an org name. */
    CHECK(oca_resolve_domain("localhost-eu", "openchime.example", d, sizeof d) == 0 &&
          strcmp(d, "localhost-eu.openchime.example") == 0);
    /* A scheme and :port are stripped. */
    CHECK(oca_resolve_domain("openchime://chat.acme.com:8443", "x", d, sizeof d) == 0 &&
          strcmp(d, "chat.acme.com") == 0);
    /* Empty workspace is rejected distinctly. */
    CHECK(oca_resolve_domain("", "x", d, sizeof d) == -1);
    /* Characters no name has: a bad workspace, not one to look up. */
    CHECK(oca_resolve_domain("bad name!", "x", d, sizeof d) == -1);
    CHECK(oca_resolve_domain("acme$", "x", d, sizeof d) == -1);
    CHECK(oca_resolve_domain("  acme  ", "openchime.example", d, sizeof d) == 0 && strcmp(d, "acme.openchime.example") == 0);
    CHECK(oca_resolve_domain("my_ws.example.com", "x", d, sizeof d) == 0 && strcmp(d, "my_ws.example.com") == 0);
    oca_endpoint ep;
    CHECK(oca_resolve("", NULL, &ep) == OCA_RESOLVE_BAD_WORKSPACE);
    /* An explicit host:port (literal IP resolves instantly, no DNS) pins the port. */
    CHECK(oca_resolve("127.0.0.1:9000", NULL, &ep) == OCA_RESOLVE_OK &&
          strcmp(ep.host, "127.0.0.1") == 0 && ep.port == 9000);

    /* The SRV parser picks the target host + port out of the wire answer. */
    char host[256]; int port = 0;
    CHECK(oca_srv_parse(SRV_ANSWER, (int)sizeof SRV_ANSWER, host, sizeof host, &port) == 0);
    CHECK(strcmp(host, "srv.acme.com") == 0 && port == 8443);
}

/* The transfer table keeps each tag's latest notice, in place, so what finished
 * between two frames is still there to read. A full table gives up its oldest
 * finished transfer before any running one, and only when all are running, its
 * oldest. */
static void test_xfer_table(void) {
    oca_model m; oca_model_init(&m);
    oca_ev e; memset(&e, 0, sizeof e);
    e.type = OCA_EV_XFER;
    e.xfer_tag = 7; e.op = 0; e.xfer_done = 10; e.xfer_total = 100; e.xfer_file = 1;
    oca_model_apply(&m, &e);
    e.xfer_tag = 8; e.op = 0; e.xfer_done = 5; e.xfer_total = 50; e.xfer_file = 0;
    oca_model_apply(&m, &e);
    e.xfer_tag = 7; e.op = 1; e.xfer_done = 100; e.xfer_total = 100; e.xfer_file = 2;
    oca_model_apply(&m, &e);
    const oca_xfer_state *x = oca_model_xfer(&m, 7);
    CHECK(x && x->phase == 1 && x->done == 100 && x->total == 100 && x->file == 2);
    CHECK(m.xfer_tag == 7);                               /* the last notice, as before */
    x = oca_model_xfer(&m, 8);
    CHECK(x && x->phase == 0 && x->done == 5);
    CHECK(oca_model_xfer(&m, 9) == NULL && oca_model_xfer(&m, 0) == NULL);
    e.xfer_tag = 0; oca_model_apply(&m, &e);               /* no tag, no entry */
    CHECK(oca_model_xfer(&m, 0) == NULL);

    /* Fill it: 7 (finished) and 8 (running) are the two oldest. */
    for (uint64_t t = 100; t < 100 + OCA_MODEL_XFERS - 2; t++) {
        e.xfer_tag = t; e.op = 0; oca_model_apply(&m, &e);
    }
    CHECK(oca_model_xfer(&m, 7) && oca_model_xfer(&m, 100 + OCA_MODEL_XFERS - 3));
    e.xfer_tag = 500; e.op = 0; oca_model_apply(&m, &e);   /* the finished one goes */
    CHECK(oca_model_xfer(&m, 7) == NULL && oca_model_xfer(&m, 8) && oca_model_xfer(&m, 500));
    e.xfer_tag = 501; e.op = 0; oca_model_apply(&m, &e);   /* all running: the oldest goes */
    CHECK(oca_model_xfer(&m, 8) == NULL && oca_model_xfer(&m, 100) && oca_model_xfer(&m, 501));
    e.xfer_tag = 100; e.op = 2; oca_model_apply(&m, &e);   /* a failure is finished too */
    e.xfer_tag = 502; e.op = 0; oca_model_apply(&m, &e);
    CHECK(oca_model_xfer(&m, 100) == NULL && oca_model_xfer(&m, 101) && oca_model_xfer(&m, 502));
    oca_model_free(&m);
}

/* The model's sticky last_error (the login flow reads it to tell auth-fail from
 * unreachable): set by an error, preserved across the "disconnected" line, and
 * cleared on a successful auth. */
static void test_last_error(void) {
    oca_model m; oca_model_init(&m);
    oca_ev *e = oca_ev_new(OCA_EV_ERROR); e->body = strdup(T_ERR);
    oca_model_apply(&m, e); oca_ev_free(e);
    CHECK(strcmp(m.last_error, T_ERR) == 0);
    e = oca_ev_new(OCA_EV_DISCONNECTED); oca_model_apply(&m, e); oca_ev_free(e);
    CHECK(strcmp(m.last_error, T_ERR) == 0 && m.connected == false);   /* not overwritten */
    e = oca_ev_new(OCA_EV_AUTH_OK); e->user_id = 7; oca_model_apply(&m, e); oca_ev_free(e);
    CHECK(m.last_error[0] == '\0');                                            /* cleared on auth */
    oca_model_free(&m);
    /* Greeted: the workspace answered, the sign-in under way; dropped, not. */
    oca_model_init(&m);
    CHECK(!m.greeted);
    e = oca_ev_new(OCA_EV_WELCOMED); oca_model_apply(&m, e); oca_ev_free(e);
    CHECK(m.greeted && !m.connected && !m.authed);
    e = oca_ev_new(OCA_EV_DISCONNECTED); oca_model_apply(&m, e); oca_ev_free(e);
    CHECK(!m.greeted);
    oca_model_free(&m);
}

/* A mock ocp_secret (in-memory keyring) for the credential-cache routing test. */
/* `val` is sized well past the credential blob for the same reason the libsecret
 * backend's hex buffer is: a mock that starts refusing writes when the blob grows
 * would fail these tests everywhere except at the line that actually changed. */
static struct { char account[64]; uint8_t val[1024]; size_t len; int used; } g_mock[8];
static int mock_get(void *ctx, const char *a, uint8_t *out, size_t cap, size_t *len) {
    (void)ctx;
    for (int i = 0; i < 8; i++)
        if (g_mock[i].used && strcmp(g_mock[i].account, a) == 0) {
            if (g_mock[i].len > cap) return 0;
            memcpy(out, g_mock[i].val, g_mock[i].len); *len = g_mock[i].len; return 1;
        }
    return 0;
}
/* What the backend actually holds, so the migration can be asserted on bytes
 * rather than on the API agreeing with itself. */
static size_t mock_len_of(const char *a) {
    for (int i = 0; i < 8; i++)
        if (g_mock[i].used && strcmp(g_mock[i].account, a) == 0) return g_mock[i].len;
    return 0;
}
static int mock_ver_of(const char *a) {
    for (int i = 0; i < 8; i++)
        if (g_mock[i].used && strcmp(g_mock[i].account, a) == 0) return g_mock[i].val[0];
    return -1;
}

static int mock_put(void *ctx, const char *a, const uint8_t *v, size_t n) {
    (void)ctx;
    if (n > sizeof g_mock[0].val) return 0;
    for (int i = 0; i < 8; i++)
        if (!g_mock[i].used || strcmp(g_mock[i].account, a) == 0) {
            g_mock[i].used = 1; snprintf(g_mock[i].account, sizeof g_mock[i].account, "%s", a);
            memcpy(g_mock[i].val, v, n); g_mock[i].len = n; return 1;
        }
    return 0;
}
static int mock_each(void *ctx, ocp_secret_each_cb cb, void *ud) {
    (void)ctx;
    for (int i = 0; i < 8; i++) if (g_mock[i].used) cb(ud, g_mock[i].account);
    return 1;
}
static void mock_reset(void) { memset(g_mock, 0, sizeof g_mock); }
static void mock_del(void *ctx, const char *a) {
    (void)ctx;
    for (int i = 0; i < 8; i++)
        if (g_mock[i].used && strcmp(g_mock[i].account, a) == 0) g_mock[i].used = 0;
}

/* The message/outbox replay callbacks and the .log finder that used to live
 * here went with the client's SQLite store (ARCH-88): the API they fed no
 * longer exists, so they were five definitions nothing could call. Kept as a
 * note rather than as code, because dead scaffolding reads like coverage. */

/* Capture the workspace book in call order (most-recently-used first). */
struct book_capture { int n; char ws[4][64]; char label[4][64]; char user[4][64]; };
static void book_cb(void *ctx, const char *workspace, const char *label,
                    const char *username, uint64_t last_used_ms) {
    (void)last_used_ms;
    struct book_capture *b = ctx;
    if (b->n >= 4) return;
    snprintf(b->ws[b->n],    sizeof b->ws[0],    "%s", workspace ? workspace : "");
    snprintf(b->label[b->n], sizeof b->label[0], "%s", label     ? label     : "");
    snprintf(b->user[b->n],  sizeof b->user[0],  "%s", username  ? username  : "");
    b->n++;
}

/* ARCH-88: the client writes NOTHING to disk. The store is a thin front for the
 * OS credential store, so with no keyring attached nothing persists at all —
 * which is the contract the sign-in screen's "Remember me = off" relies on. */
static void test_store_no_persistence_without_keyring(void) {
    oca_store *s = oca_store_open(tpath("itest_core_nostore"));
    CHECK(s != NULL);
    if (!s) return;
    uint8_t tok[OCW_SESSION_TOKEN_LEN], pin[OCN_TLS_FINGERPRINT_LEN], got[OCW_SESSION_TOKEN_LEN];
    memset(tok, 0xAB, sizeof tok); memset(pin, 0xCD, sizeof pin);
    oca_store_save_session(s, "acme:443", tok, 0, "dana");
    oca_store_save_pin(s, "acme:443", pin);
    oca_store_workspace_remember(s, "acme:443", "acme.example.com", "dana", 1000);
    CHECK(oca_store_load_session(s, "acme:443", got, NULL, 0) == 0);
    /* A trusted certificate is held in memory for the app's run, so one
     * sign-in does not ask about it on each connection; nothing is written. */
    CHECK(oca_store_load_pin(s, "acme:443", got) == 1 && memcmp(got, pin, sizeof pin) == 0);
    struct book_capture b; memset(&b, 0, sizeof b);
    oca_store_workspace_each(s, book_cb, &b);
    CHECK(b.n == 0);
    oca_store_clear_pin(s, "acme:443");
    CHECK(oca_store_load_pin(s, "acme:443", got) == 0);
    oca_store_close(s);
}

/* The audience id kept beside a book entry (WORKSPACE_INFO): an email link finds
 * the workspace it means among those this device knows, and no other. */
static void test_workspace_audience(void) {
    mock_reset();
    ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    oca_store *s = oca_store_open(tpath("itest_core_audience"));
    CHECK(s != NULL);
    if (!s) return;
    oca_store_set_secret(s, &sec);
    char ws[256];

    /* Not kept for a workspace the book does not have. */
    oca_store_workspace_note_audience(s, "acme:443", "ws_acme000000");
    CHECK(!oca_store_workspace_by_audience(s, "ws_acme000000", ws, sizeof ws));

    oca_store_workspace_remember(s, "acme:443",   "acme.example.com",   "dana", 1000);
    oca_store_workspace_remember(s, "globex:443", "globex.example.com", "dana", 2000);
    oca_store_workspace_note_audience(s, "acme:443", "ws_acme000000");
    oca_store_workspace_note_audience(s, "globex:443", "ws_globex0000");
    CHECK(oca_store_workspace_by_audience(s, "ws_acme000000", ws, sizeof ws) && !strcmp(ws, "acme:443"));
    CHECK(oca_store_workspace_by_audience(s, "ws_globex0000", ws, sizeof ws) && !strcmp(ws, "globex:443"));
    CHECK(!oca_store_workspace_by_audience(s, "ws_initech000", ws, sizeof ws));

    /* Re-signing in keeps it; clearing it ("" -- the workspace left the services)
     * stops the link finding it. */
    oca_store_workspace_remember(s, "acme:443", NULL, NULL, 3000);
    CHECK(oca_store_workspace_by_audience(s, "ws_acme000000", ws, sizeof ws) && !strcmp(ws, "acme:443"));
    oca_store_workspace_note_audience(s, "acme:443", "");
    CHECK(!oca_store_workspace_by_audience(s, "ws_acme000000", ws, sizeof ws));

    /* Forgetting the workspace forgets its audience with it. */
    oca_store_workspace_forget(s, "globex:443");
    CHECK(!oca_store_workspace_by_audience(s, "ws_globex0000", ws, sizeof ws));
    oca_store_close(s);
}

static void test_workspace_book(void) {
    /* The book IS the credential store's contents now (one entry per workspace),
     * so it needs the keyring attached from the start. */
    mock_reset();
    ocp_secret book_sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    oca_store *s = oca_store_open(tpath("itest_core_book"));
    CHECK(s != NULL);
    if (!s) return;
    oca_store_set_secret(s, &book_sec);

    oca_store_workspace_remember(s, "acme:443",   "acme.example.com",   "dana", 1000);
    oca_store_workspace_remember(s, "globex:443", "globex.example.com", "dana", 2000);

    /* Most-recently-used first: globex (2000) before acme (1000). */
    struct book_capture b; memset(&b, 0, sizeof b);
    oca_store_workspace_each(s, book_cb, &b);
    CHECK(b.n == 2);
    CHECK(strcmp(b.ws[0], "globex:443") == 0);
    CHECK(strcmp(b.ws[1], "acme:443") == 0);
    CHECK(strcmp(b.label[1], "acme.example.com") == 0);

    /* Re-touching acme moves it to the front, and a NULL label/username keeps
     * what was stored rather than blanking the switcher entry. */
    oca_store_workspace_remember(s, "acme:443", NULL, NULL, 3000);
    struct book_capture b2; memset(&b2, 0, sizeof b2);
    oca_store_workspace_each(s, book_cb, &b2);
    CHECK(b2.n == 2);
    CHECK(strcmp(b2.ws[0], "acme:443") == 0);
    CHECK(strcmp(b2.label[0], "acme.example.com") == 0);
    CHECK(strcmp(b2.user[0], "dana") == 0);

    /* Forgetting a workspace deletes its whole credential — book entry AND token
     * — in one go, leaving nothing behind. */
    uint8_t tok[OCW_SESSION_TOKEN_LEN];
    for (unsigned i = 0; i < OCW_SESSION_TOKEN_LEN; i++) tok[i] = (uint8_t)(i + 1);
    oca_store_save_session(s, "acme:443", tok, 0, "dana");
    CHECK(oca_store_load_session(s, "acme:443", tok, NULL, 0) == 1);

    oca_store_workspace_forget(s, "acme:443");
    struct book_capture b3; memset(&b3, 0, sizeof b3);
    oca_store_workspace_each(s, book_cb, &b3);
    CHECK(b3.n == 1 && strcmp(b3.ws[0], "globex:443") == 0);
    CHECK(oca_store_load_session(s, "acme:443", tok, NULL, 0) == 0);
    oca_store_close(s);
}

/* With a secret set, the session token round-trips through the keyring vtable and
 * does NOT land in the SQLite column; clearing goes through the vtable too. */
/* Whose token is it? This is the assertion the first attempt at the fix could
 * not have passed: it compared against the BOOK's username, which the Win32
 * client writes with the account it is about to TRY, immediately after starting
 * the net thread (connect_start). So the book said "bob" while the token was
 * alice's, the comparison agreed, and the second client came up as the first
 * one's user. The token's account is written only with the token, by the code
 * that obtained it, and nothing a frontend does can move it. */
static void test_session_owner(void) {
    mock_reset();
    ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    oca_store *s = oca_store_open("ignored");
    CHECK(s != NULL);
    if (!s) return;
    oca_store_set_secret(s, &sec);

    uint8_t tok[OCW_SESSION_TOKEN_LEN];
    for (unsigned i = 0; i < OCW_SESSION_TOKEN_LEN; i++) tok[i] = (uint8_t)(0xA0 + i);
    char who[128];

    /* No token, no owner. */
    CHECK(oca_store_session_user(s, "acme:443", who, sizeof who) == 0);

    oca_store_save_session(s, "acme:443", tok, 0, "alice");
    CHECK(oca_store_session_user(s, "acme:443", who, sizeof who) == 1 && strcmp(who, "alice") == 0);

    /* Exactly what the GUI does at connect time, for an account that has not
     * authenticated and may never. The token is still alice's. */
    oca_store_workspace_remember(s, "acme:443", "acme:443", "bob", 1000);
    CHECK(oca_store_session_user(s, "acme:443", who, sizeof who) == 1 && strcmp(who, "alice") == 0);

    /* A silent reconnect names nobody and must not blank the record. */
    oca_store_save_session(s, "acme:443", tok, 0, "");
    CHECK(oca_store_session_user(s, "acme:443", who, sizeof who) == 1 && strcmp(who, "alice") == 0);

    /* Signing in as somebody else replaces both together. */
    oca_store_save_session(s, "acme:443", tok, 0, "bob");
    CHECK(oca_store_session_user(s, "acme:443", who, sizeof who) == 1 && strcmp(who, "bob") == 0);

    /* The owner goes out with the token, and the pin stays. */
    uint8_t pin[OCN_TLS_FINGERPRINT_LEN];
    for (unsigned i = 0; i < OCN_TLS_FINGERPRINT_LEN; i++) pin[i] = (uint8_t)(i + 7);
    oca_store_save_pin(s, "acme:443", pin);
    oca_store_clear_session(s, "acme:443");
    CHECK(oca_store_session_user(s, "acme:443", who, sizeof who) == 0);
    CHECK(oca_store_load_session(s, "acme:443", tok, NULL, 0) == 0);
    uint8_t back[OCN_TLS_FINGERPRINT_LEN];
    CHECK(oca_store_load_pin(s, "acme:443", back) == 1 && memcmp(back, pin, sizeof pin) == 0);
    oca_store_close(s);
}

/* An entry written by a client from before tokens recorded their account is read,
 * not discarded. Discarding it would take the trusted fingerprint with it, and a dropped pin
 * is a silent re-pin on the next connect (ARCH-10) — a downgrade in what the
 * client promises, paid by everyone who upgrades. */
static void test_store_legacy_entry(void) {
    mock_reset();
    ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    oca_store *s = oca_store_open("ignored");
    CHECK(s != NULL);
    if (!s) return;
    oca_store_set_secret(s, &sec);

    /* Version 1: [ver][flags][expiry][token 32][pin 32][last_used][label 128][user 128]. */
    enum { V1_LABEL = 128, V1_USER = 128,
           V1_BLOB = 2 + 8 + OCW_SESSION_TOKEN_LEN + OCN_TLS_FINGERPRINT_LEN + 8 + V1_LABEL + V1_USER };
    uint8_t v1[V1_BLOB];
    memset(v1, 0, sizeof v1);
    v1[0] = 1;
    v1[1] = 1 | 2 | 4;                                  /* token + pin + book */
    for (unsigned i = 0; i < OCW_SESSION_TOKEN_LEN; i++) v1[10 + i] = (uint8_t)(i + 1);
    for (unsigned i = 0; i < OCN_TLS_FINGERPRINT_LEN; i++)
        v1[10 + OCW_SESSION_TOKEN_LEN + i] = (uint8_t)(0x40 + i);
    char *lbl = (char *)(v1 + 18 + OCW_SESSION_TOKEN_LEN + OCN_TLS_FINGERPRINT_LEN);
    snprintf(lbl, V1_LABEL, "%s", "acme.example.com");
    snprintf(lbl + V1_LABEL, V1_USER, "%s", "dana");
    CHECK(mock_put(NULL, "acme:443", v1, sizeof v1) == 1);

    /* Everything it held survives being read by this version... */
    uint8_t tok[OCW_SESSION_TOKEN_LEN], pin[OCN_TLS_FINGERPRINT_LEN];
    CHECK(oca_store_load_session(s, "acme:443", tok, NULL, 0) == 1 && tok[0] == 1);
    CHECK(oca_store_load_pin(s, "acme:443", pin) == 1 && pin[0] == 0x40);
    struct book_capture b; memset(&b, 0, sizeof b);
    oca_store_workspace_each(s, book_cb, &b);
    CHECK(b.n == 1 && strcmp(b.label[0], "acme.example.com") == 0 && strcmp(b.user[0], "dana") == 0);
    /* ...and the one thing it cannot hold reads as unknown, not as nobody. */
    char who[128];
    CHECK(oca_store_session_user(s, "acme:443", who, sizeof who) == 0);

    /* The next write of anything upgrades the entry in place, keeping the rest. */
    oca_store_save_pin(s, "acme:443", pin);
    CHECK(mock_len_of("acme:443") > (size_t)V1_BLOB && mock_ver_of("acme:443") == OCA_STORE_ENTRY_VERSION);
    CHECK(oca_store_load_session(s, "acme:443", tok, NULL, 0) == 1 && tok[0] == 1);
    memset(&b, 0, sizeof b);
    oca_store_workspace_each(s, book_cb, &b);
    CHECK(b.n == 1 && strcmp(b.user[0], "dana") == 0);
    oca_store_close(s);
}

/* A version 4 entry -- what every install holds that has not run a client since
 * the audience was added -- is read with all it held, has no audience, and is
 * upgraded in place by the next write, keeping the rest. Built from the layout
 * store.c documents, as the version 1 case is, so the bytes are the old
 * client's and not this one's. */
static void test_store_v4_entry(void) {
    mock_reset();
    ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    oca_store *s = oca_store_open("ignored");
    CHECK(s != NULL);
    if (!s) return;
    oca_store_set_secret(s, &sec);

    /* Version 4: [ver][flags][expiry][token 32][pin 32][last_used][label 128][user 128]
     * [owner 128][device key 32][peers 16 x (user id u64, fingerprint 16)].
     * Version 5 appends the audience, 132 bytes. */
    enum { V4_LABEL = 128, V4_USER = 128, V4_OWNER = 128, V4_PEERS = 16, V4_PEER = 8 + OCA_STORE_PEER_FP,
           V4_AUD = 132,
           V4_HEAD = 2 + 8 + OCW_SESSION_TOKEN_LEN + OCN_TLS_FINGERPRINT_LEN + 8,
           V4_DEVKEY = V4_HEAD + V4_LABEL + V4_USER + V4_OWNER,
           V4_PEER0 = V4_DEVKEY + OCX_X25519_LEN,
           V4_BLOB = V4_PEER0 + V4_PEERS * V4_PEER };
    uint8_t v4[V4_BLOB];
    memset(v4, 0, sizeof v4);
    v4[0] = 4;
    v4[1] = 1 | 2 | 4 | 8 | 16 | 32;                    /* token, pin, book, owner, device key, peers */
    for (unsigned i = 0; i < OCW_SESSION_TOKEN_LEN; i++) v4[10 + i] = (uint8_t)(i + 1);
    for (unsigned i = 0; i < OCN_TLS_FINGERPRINT_LEN; i++)
        v4[10 + OCW_SESSION_TOKEN_LEN + i] = (uint8_t)(0x40 + i);
    char *lbl = (char *)(v4 + V4_HEAD);
    snprintf(lbl, V4_LABEL, "%s", "acme.example.com");
    snprintf(lbl + V4_LABEL, V4_USER, "%s", "dana");
    snprintf(lbl + V4_LABEL + V4_USER, V4_OWNER, "%s", "dana");
    uint8_t sk[OCX_X25519_LEN], pk[OCX_X25519_LEN];
    for (unsigned i = 0; i < OCX_X25519_LEN; i++) sk[i] = (uint8_t)(0x11 + i);
    memcpy(v4 + V4_DEVKEY, sk, sizeof sk);
    CHECK(ocx_x25519_public(sk, pk) == 0);
    uint8_t fp[OCA_STORE_PEER_FP];
    memset(fp, 0x5a, sizeof fp);
    v4[V4_PEER0] = 77;                                   /* user id 77, little-endian */
    memcpy(v4 + V4_PEER0 + 8, fp, sizeof fp);
    CHECK(mock_put(NULL, "acme:443", v4, sizeof v4) == 1);

    /* Everything it held is read... */
    uint8_t tok[OCW_SESSION_TOKEN_LEN], pin[OCN_TLS_FINGERPRINT_LEN], sk2[OCX_X25519_LEN], pk2[OCX_X25519_LEN];
    char who[128], ws[64];
    CHECK(oca_store_load_session(s, "acme:443", tok, NULL, 0) == 1 && tok[0] == 1 && tok[OCW_SESSION_TOKEN_LEN - 1] == OCW_SESSION_TOKEN_LEN);
    CHECK(oca_store_load_pin(s, "acme:443", pin) == 1 && pin[0] == 0x40);
    CHECK(oca_store_session_user(s, "acme:443", who, sizeof who) == 1 && strcmp(who, "dana") == 0);
    CHECK(oca_store_device_key(s, "acme:443", sk2, pk2) == 1 && memcmp(sk2, sk, sizeof sk) == 0 && memcmp(pk2, pk, sizeof pk) == 0);
    CHECK(oca_store_peer_check(s, "acme:443", 77, fp) == 1);
    /* ...reading wrote nothing, and it has no audience. */
    CHECK(mock_len_of("acme:443") == (size_t)V4_BLOB && mock_ver_of("acme:443") == 4);
    CHECK(oca_store_workspace_by_audience(s, "ws_acme000000", ws, sizeof ws) == 0);

    /* The next write upgrades it in place to the current version and length... */
    oca_store_workspace_note_audience(s, "acme:443", "ws_acme000000");
    CHECK(mock_len_of("acme:443") == (size_t)(V4_BLOB + V4_AUD) && mock_ver_of("acme:443") == OCA_STORE_ENTRY_VERSION);
    CHECK(oca_store_workspace_by_audience(s, "ws_acme000000", ws, sizeof ws) == 1 && strcmp(ws, "acme:443") == 0);
    /* ...keeping all the rest. */
    CHECK(oca_store_load_session(s, "acme:443", tok, NULL, 0) == 1 && tok[0] == 1);
    CHECK(oca_store_load_pin(s, "acme:443", pin) == 1 && pin[0] == 0x40);
    CHECK(oca_store_session_user(s, "acme:443", who, sizeof who) == 1 && strcmp(who, "dana") == 0);
    CHECK(oca_store_device_key(s, "acme:443", sk2, pk2) == 1 && memcmp(sk2, sk, sizeof sk) == 0);
    CHECK(oca_store_peer_check(s, "acme:443", 77, fp) == 1);
    struct book_capture b; memset(&b, 0, sizeof b);
    oca_store_workspace_each(s, book_cb, &b);
    CHECK(b.n == 1 && strcmp(b.label[0], "acme.example.com") == 0 && strcmp(b.user[0], "dana") == 0);
    oca_store_close(s);
}

/* The key a workspace's entry is filed under is the workspace as NAMED — one
 * spelling per workspace, whatever address it resolves to. */
static void test_workspace_key(void) {
    static const struct { const char *typed, *want; } T[] = {
        { "acme",                         "acme.openchime.test" },   /* bare name -> the suffix */
        { "Acme",                         "acme.openchime.test" },   /* one spelling */
        { "  acme",                       "acme.openchime.test" },
        { "acme.openchime.test",          "acme.openchime.test" },   /* idempotent: a key is a name */
        { "Chat.Acme.Example",            "chat.acme.example" },
        { "chat.acme.example.",           "chat.acme.example" },
        { "https://chat.acme.example/x",  "chat.acme.example" },
        { "chat.acme.example:8443",       "chat.acme.example:8443" }, /* a typed port is part of the name */
        { "127.0.0.1:8443",               "127.0.0.1:8443" },
        { "LocalHost:9443",               "localhost:9443" },
        { "acme:0",                       "acme.openchime.test" },    /* not a port */
        { "acme:99999",                   "acme.openchime.test" },
        /* An address is its own key, in one spelling: IPv6 in brackets, so a
         * port after it is not read as part of it (the air-gapped case). */
        { "10.0.0.5",                     "10.0.0.5" },
        { "[2001:DB8:0:0::10]:9640",      "[2001:db8::10]:9640" },
        { "[2001:db8::10]:9640",          "[2001:db8::10]:9640" },
        { "2001:db8::10",                 "[2001:db8::10]" },
        { "[::1]",                        "[::1]" },
        { "openchime://[::1]:9443/x",     "[::1]:9443" },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        char key[288] = "";
        CHECK(oca_workspace_key(T[i].typed, "openchime.test", key, sizeof key) == 0);
        if (strcmp(key, T[i].want) != 0) printf("  key(%s) = %s, want %s\n", T[i].typed, key, T[i].want);
        CHECK(strcmp(key, T[i].want) == 0);
    }
    char key[288], tiny[4];
    CHECK(oca_workspace_key("", "openchime.test", key, sizeof key) != 0);
    CHECK(oca_workspace_key("acme", "openchime.test", tiny, sizeof tiny) != 0);
}

/* What a connection names in its handshake: the workspace's domain, never an
 * address (RFC 6066 §3), whatever port or brackets came with it. */
static void test_sni_name(void) {
    static const struct { const char *in, *want; } T[] = {
        { "acme.workspace.openchime.test",      "acme.workspace.openchime.test" },
        { "chat.acme.example:8443",             "chat.acme.example" },
        { "localhost",                          "localhost" },        /* a name, and sent */
        { "localhost:9443",                     "localhost" },
        { "127.0.0.1",                          NULL },
        { "127.0.0.1:8443",                     NULL },
        { "::1",                                NULL },
        { "2001:db8::1",                        NULL },
        { "[2001:db8::1]:443",                  NULL },
        { "[::1]",                              NULL },
        { "",                                   NULL },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        char out[256] = "x";
        int sent = oca_sni_name(T[i].in, out, sizeof out);
        if (sent != (T[i].want != NULL) || (T[i].want && strcmp(out, T[i].want) != 0))
            printf("  sni(%s) = %d \"%s\"\n", T[i].in, sent, out);
        CHECK(sent == (T[i].want != NULL));
        CHECK(T[i].want ? strcmp(out, T[i].want) == 0 : out[0] == '\0');
    }
    /* A bare name resolves under the managed suffix; in development mode OPENCHIME_DEV_SUFFIX wins. */
    char d[256];
    unsetenv("OPENCHIME_DEV_SUFFIX");
    CHECK(oca_resolve_domain("acme", oca_default_suffix(), d, sizeof d) == 0);
    CHECK(strcmp(d, "acme.workspace.openchime.io") == 0);
    setenv("OPENCHIME_DEV_SUFFIX", "chat.example", 1);
    CHECK(oca_resolve_domain("acme", oca_default_suffix(), d, sizeof d) == 0 && strcmp(d, "acme.chat.example") == 0);
    unsetenv("OPENCHIME_DEV_SUFFIX");
}

struct moved_label { const char *workspace; char label[256]; };
static void moved_label_cb(void *ctx, const char *workspace, const char *label,
                           const char *username, uint64_t last_used_ms) {
    struct moved_label *m = ctx;
    (void)username; (void)last_used_ms;
    if (strcmp(workspace, m->workspace) == 0) snprintf(m->label, sizeof m->label, "%s", label ? label : "");
}

/* A workspace that moved (WORKSPACE_ADDRESS) is filed under its new address, its
 * session and book entry with it, so the next connection dials the new one. The
 * same address, or none, changes nothing. */
static void test_workspace_move(void) {
    mock_reset();
    unsetenv("OPENCHIME_DEV_SUFFIX");
    ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    oca_store *s = oca_store_open("ignored");
    CHECK(s != NULL);
    if (!s) return;
    oca_store_set_secret(s, &sec);

    uint8_t tok[OCW_SESSION_TOKEN_LEN], got[OCW_SESSION_TOKEN_LEN];
    memset(tok, 0x5a, sizeof tok);
    oca_store_save_session(s, "acme.workspace.openchime.io", tok, 0, "dana");
    oca_store_workspace_remember(s, "acme.workspace.openchime.io", "acme", "dana", 5);

    char key[288];
    CHECK(oca_workspace_move(s, "acme.workspace.openchime.io", "acme.workspace.openchime.io", key, sizeof key) == 0);
    CHECK(oca_workspace_move(s, "acme.workspace.openchime.io", "", key, sizeof key) == 0);

    CHECK(oca_workspace_move(s, "acme.workspace.openchime.io", "Acme-New.workspace.openchime.io", key, sizeof key) == 1);
    CHECK(strcmp(key, "acme-new.workspace.openchime.io") == 0);
    CHECK(oca_store_load_session(s, key, got, NULL, 0) == 1 && memcmp(got, tok, sizeof tok) == 0);
    CHECK(mock_len_of("acme.workspace.openchime.io") == 0);
    struct moved_label m = { key, "" };
    oca_store_workspace_each(s, moved_label_cb, &m);
    CHECK(strcmp(m.label, "Acme-New.workspace.openchime.io") == 0);

    /* Connected by an IP address, then told the name its daemon took from
     * central (TLS.md, the `central` source): everything moves to the name. */
    oca_store_save_session(s, "203.0.113.7", tok, 0, "dana");
    oca_store_workspace_remember(s, "203.0.113.7", "acme", "dana", 5);
    CHECK(oca_workspace_move(s, "203.0.113.7", "acme.example.net", key, sizeof key) == 1);
    CHECK(strcmp(key, "acme.example.net") == 0);
    CHECK(oca_store_load_session(s, key, got, NULL, 0) == 1 && memcmp(got, tok, sizeof tok) == 0);
    CHECK(mock_len_of("203.0.113.7") == 0);

    /* Nothing kept (Remember-me off): only the key moves. */
    CHECK(oca_workspace_move(NULL, "beta.workspace.openchime.io", "gamma.workspace.openchime.io", key, sizeof key) == 1);
    CHECK(strcmp(key, "gamma.workspace.openchime.io") == 0);
    oca_store_close(s);
}

/* An entry from when the key was the resolved address moves to the name — all of
 * it, once — and an entry already under the name keeps what it has. */
static void test_store_adopt(void) {
    mock_reset();
    ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    oca_store *s = oca_store_open("ignored");
    CHECK(s != NULL);
    if (!s) return;
    oca_store_set_secret(s, &sec);

    uint8_t tok[OCW_SESSION_TOKEN_LEN], pin[OCN_TLS_FINGERPRINT_LEN], sk[32], pk[32];
    memset(tok, 0x11, sizeof tok); memset(pin, 0x22, sizeof pin);
    oca_store_save_session(s, "edge7.host.example:443", tok, 0, "dana");
    oca_store_save_pin(s, "edge7.host.example:443", pin);
    CHECK(oca_store_device_key(s, "edge7.host.example:443", sk, pk) == 1);
    oca_store_workspace_remember(s, "edge7.host.example:443", "acme", "dana", 5);

    CHECK(oca_store_adopt(s, "acme.openchime.test", "edge7.host.example:443") == 1);
    uint8_t got[OCW_SESSION_TOKEN_LEN], gpin[OCN_TLS_FINGERPRINT_LEN], sk2[32], pk2[32];
    char owner[64];
    CHECK(oca_store_load_session(s, "acme.openchime.test", got, NULL, 0) == 1 && memcmp(got, tok, sizeof tok) == 0);
    CHECK(oca_store_session_user(s, "acme.openchime.test", owner, sizeof owner) == 1 && strcmp(owner, "dana") == 0);
    CHECK(oca_store_load_pin(s, "acme.openchime.test", gpin) == 1 && memcmp(gpin, pin, sizeof pin) == 0);
    CHECK(oca_store_device_key(s, "acme.openchime.test", sk2, pk2) == 1 && memcmp(sk, sk2, 32) == 0);
    CHECK(mock_len_of("edge7.host.example:443") == 0);             /* the old entry is gone */
    /* Again is nothing; so is a key adopting itself, and a legacy that is not there. */
    CHECK(oca_store_adopt(s, "acme.openchime.test", "edge7.host.example:443") == 0);
    CHECK(oca_store_adopt(s, "acme.openchime.test", "acme.openchime.test") == 0);
    CHECK(oca_store_load_session(s, "acme.openchime.test", got, NULL, 0) == 1);

    /* What the Win32 client left: the book under what was typed, the token under the
     * address. They merge, and what the name already holds is never overwritten. */
    uint8_t tokB[OCW_SESSION_TOKEN_LEN], pinB[OCN_TLS_FINGERPRINT_LEN], pinOld[OCN_TLS_FINGERPRINT_LEN];
    memset(tokB, 0x33, sizeof tokB); memset(pinB, 0x44, sizeof pinB); memset(pinOld, 0x55, sizeof pinOld);
    oca_store_workspace_remember(s, "beta.openchime.test", "Beta", "erik", 9);   /* book only */
    oca_store_save_pin(s, "beta.openchime.test", pinB);                          /* the name's own pin */
    oca_store_save_session(s, "10.0.0.9:443", tokB, 0, "erik");
    oca_store_save_pin(s, "10.0.0.9:443", pinOld);
    CHECK(oca_store_adopt(s, "beta.openchime.test", "10.0.0.9:443") == 1);
    CHECK(oca_store_load_session(s, "beta.openchime.test", got, NULL, 0) == 1 && memcmp(got, tokB, sizeof tokB) == 0);
    CHECK(oca_store_load_pin(s, "beta.openchime.test", gpin) == 1 && memcmp(gpin, pinB, sizeof pinB) == 0);
    CHECK(mock_len_of("10.0.0.9:443") == 0);
    oca_store_close(s);
}

static void test_secret_routing(void) {
    memset(g_mock, 0, sizeof g_mock);
    ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    const char *sp = tpath("itest_core_secret.db");
    unlink_db(sp);

    uint8_t tok[OCW_SESSION_TOKEN_LEN];
    for (unsigned i = 0; i < OCW_SESSION_TOKEN_LEN; i++) tok[i] = (uint8_t)(i + 1);

    oca_store *s = oca_store_open(sp);
    CHECK(s != NULL);
    if (s) {
        oca_store_set_secret(s, &sec);
        oca_store_save_session(s, "host:1", tok, 0, "dana");
        uint8_t got[OCW_SESSION_TOKEN_LEN];
        CHECK(oca_store_load_session(s, "host:1", got, NULL, 0) == 1 &&
              memcmp(got, tok, OCW_SESSION_TOKEN_LEN) == 0);      /* via the keyring */
        oca_store_close(s);
    }
    /* Reopen WITHOUT the secret: the token is not in SQLite (it went to the mock). */
    oca_store *s2 = oca_store_open(sp);
    CHECK(s2 != NULL);
    if (s2) {
        uint8_t g2[OCW_SESSION_TOKEN_LEN];
        CHECK(oca_store_load_session(s2, "host:1", g2, NULL, 0) == 0);
        oca_store_close(s2);
    }
    /* Clear via the secret. */
    oca_store *s3 = oca_store_open(sp);
    if (s3) {
        oca_store_set_secret(s3, &sec);
        oca_store_clear_session(s3, "host:1");
        uint8_t g3[OCW_SESSION_TOKEN_LEN];
        CHECK(oca_store_load_session(s3, "host:1", g3, NULL, 0) == 0);
        oca_store_close(s3);
    }
    unlink_db(sp);
}

/* Build a model with one channel and one other user, ready to be fed replies. */
static void notice_fixture(oca_model *m) {
    oca_model_init(m);
    m->user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 1; e.body = strdup("alice"); oca_model_apply(m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER; e.user_id = 2; e.body = strdup("bob"); oca_model_apply(m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL; e.channel_id = 10; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.is_public = 1; e.body = strdup("general"); e.server_time = 10;
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
}

static void feed_reply(oca_model *m, uint64_t message_id, uint64_t author,
                       int participant, const char *body) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_THREAD_REPLY;
    e.channel_id = 10; e.parent_id = 500; e.message_id = message_id;
    e.author_id = author; e.server_time = 100 + message_id; e.count = 1;
    e.participant = (uint8_t)participant;
    e.body = strdup(body);
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body);
}

/* A thread reply also posted to the main scroll (REQ-062): the model puts it in
 * the channel's scroll as well as the thread, once, with its thread, and counts
 * and notifies it once. */
static void feed_also(oca_model *m, uint64_t message_id, uint64_t author, int participant,
                      int also, const char *body) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_THREAD_REPLY;
    e.channel_id = 10; e.parent_id = 500; e.message_id = message_id;
    e.author_id = author; e.server_time = 1000 + message_id; e.count = 1;
    e.participant = (uint8_t)participant;
    e.also_channel = (uint8_t)also;
    e.body = strdup(body);
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body);
}
static void also_fixture(oca_model *m) {
    notice_fixture(m);
    oca_ev e;                                     /* the thread's parent, alice's */
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 500; e.author_id = 1;
    e.server_time = 500; e.body = strdup("the parent");
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body);
}
static size_t copies_of(const oca_channel *c, uint64_t mid) {
    size_t n = 0;
    for (size_t i = 0; c && i < c->n_msgs; i++) if (c->msgs[i].message_id == mid) n++;
    return n;
}
static void test_also_channel_replies(void) {
    oca_thread_notice out[OCA_MAX_THREAD_NOTICES];
    {   /* In the scroll with its thread, in the open thread, the parent's count
         * bumped and the preview moved; the replay's BROADCAST adds no copy. */
        oca_model m; also_fixture(&m);
        oca_model_open_thread(&m, 10, 500);
        oca_ev e; memset(&e, 0, sizeof e);
        e.type = OCA_EV_THREAD_END; e.parent_id = 500; oca_model_apply(&m, &e);
        feed_also(&m, 700, 2, 0, 1, "to the channel too");
        const oca_channel *c = oca_model_channel(&m, 10);
        const oca_msg *r = find_msg(&m, 10, 700), *p = find_msg(&m, 10, 500);
        CHECK(r && r->parent_id == 500 && r->body && strcmp(r->body, "to the channel too") == 0);
        CHECK(p && p->reply_count == 1);
        CHECK(m.n_thread_msgs == 1 && m.thread_msgs[0].message_id == 700);
        CHECK(c && strcmp(c->preview, "to the channel too") == 0);
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 700; e.author_id = 2;
        e.parent_id = 500; e.server_time = 1700; e.body = strdup("to the channel too");
        oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        free(e.body);
        CHECK(copies_of(oca_model_channel(&m, 10), 700) == 1);
        oca_model_free(&m);
    }
    {   /* Without the flag the scroll is as it was. */
        oca_model m; also_fixture(&m);
        feed_also(&m, 701, 2, 0, 0, "only in the thread");
        const oca_channel *c = oca_model_channel(&m, 10);
        CHECK(c && c->n_msgs == 1 && find_msg(&m, 10, 701) == NULL);
        oca_model_free(&m);
    }
    {   /* In a thread I take part in: one unread, one thread notice, and the
         * channel's scan leaves it to that notice. */
        oca_model m; also_fixture(&m);
        int before = oca_model_channel(&m, 10)->unread;
        feed_also(&m, 702, 2, 1, 1, "you were in this thread");
        const oca_channel *c = oca_model_channel(&m, 10);
        CHECK(c && c->unread == before + 1);
        CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 1);
        CHECK(oca_model_notify_scan(&m, c, 500, 0, 0, NULL, NULL, NULL) == NULL);
        oca_model_free(&m);
    }
    {   /* In a thread I am not in: no thread notice, and the scan takes it as a
         * channel message. */
        oca_model m; also_fixture(&m);
        feed_also(&m, 703, 2, 0, 1, "a thread you never joined");
        const oca_channel *c = oca_model_channel(&m, 10);
        CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 0);
        const oca_msg *pick = oca_model_notify_scan(&m, c, 500, 0, 0, NULL, NULL, NULL);
        CHECK(pick && pick->message_id == 703);
        oca_model_free(&m);
    }
    {   /* A BROADCAST carrying a thread keeps it on the message. */
        oca_model m; also_fixture(&m);
        oca_ev e; memset(&e, 0, sizeof e);
        e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 704; e.author_id = 2;
        e.parent_id = 500; e.server_time = 1704; e.body = strdup("from the replay");
        oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        free(e.body);
        const oca_msg *r = find_msg(&m, 10, 704);
        CHECK(r && r->parent_id == 500);
        CHECK(find_msg(&m, 10, 500) && find_msg(&m, 10, 500)->parent_id == 0);
        oca_model_free(&m);
    }
}

/* WHICH thread replies the client considers at all (REQ-061).
 *
 * The precedence order is test_push's, swept against the daemon over all 384
 * states. What is left — and what the client alone can get wrong — is the
 * gathering: a reply is not in any scroll the client keeps, so everything about
 * whether it is even a candidate lives here. */
static void test_thread_notices(void) {
    oca_thread_notice out[OCA_MAX_THREAD_NOTICES];
    {   /* The daemon says it is not mine: nothing to consider. */
        oca_model m; notice_fixture(&m);
        feed_reply(&m, 1, 2, 0, "not your thread");
        CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 0);
        oca_model_free(&m);
    }
    {   /* Mine, from someone else: a toast, and the body travels with it. */
        oca_model m; notice_fixture(&m);
        feed_reply(&m, 1, 2, 1, T_ANSWER);
        CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 1);
        CHECK(out[0].message_id == 1 && out[0].author_id == 2);
        CHECK(strcmp(out[0].body, T_ANSWER) == 0);
        oca_model_free(&m);
    }
    {   /* My own reply, in my own thread. Your own words are not news, and the
         * model must not queue one at all — a later take cannot tell it apart. */
        oca_model m; notice_fixture(&m);
        feed_reply(&m, 1, 1, 1, "my own reply");
        CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 0);
        oca_model_free(&m);
    }
    {   /* A LIST_THREAD replay. The frames are identical to live ones and carry
         * the same true participation byte, so only the in-flight mark tells
         * history from news — and the terminator ends it. */
        oca_model m; notice_fixture(&m);
        oca_model_open_thread(&m, 10, 500);
        feed_reply(&m, 1, 2, 1, "an old reply");
        feed_reply(&m, 2, 2, 1, "another old one");
        CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 0);
        oca_ev e;
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_THREAD_END; e.parent_id = 500; e.count = 2;
        oca_model_apply(&m, &e);
        feed_reply(&m, 3, 2, 1, "a live one");
        CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 1);
        CHECK(out[0].message_id == 3);
        oca_model_free(&m);
    }
    {   /* Closing a thread clears the mark too. A replay that never arrives —
         * the request failed, or the user closed the pane first — would
         * otherwise silence every reply for the rest of the session. */
        oca_model m; notice_fixture(&m);
        oca_model_open_thread(&m, 10, 500);
        oca_model_close_thread(&m);
        feed_reply(&m, 1, 2, 1, "live after a closed thread");
        CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 1);
        oca_model_free(&m);
    }
    {   /* Every thread in the conversation followed (REQ-282): the daemon's
         * participation byte carries it, so a thread never written in toasts,
         * and the conversation's mute still silences it, as the push does. */
        oca_model m; notice_fixture(&m);
        oca_channel *c = oca_model_channel(&m, 10);
        CHECK(c != NULL);
        if (c) {
            c->follow_threads = 1;
            feed_reply(&m, 1, 2, 1, "a thread never written in");
            CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 1);
            c->muted = 1;
            feed_reply(&m, 2, 2, 1, "and muted");
            CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 0);
        }
        oca_model_free(&m);
    }
    {   /* Taking DRAINS: a reply is considered once, whatever the verdict, or a
         * timer that runs every tick would toast it every tick. */
        oca_model m; notice_fixture(&m);
        feed_reply(&m, 1, 2, 1, "once");
        CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 1);
        CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 0);
        /* Silenced by quiet hours, and still drained — it was considered. */
        feed_reply(&m, 2, 2, 1, "during quiet hours");
        CHECK(oca_model_thread_notify_take(&m, 1, 0, out, OCA_MAX_THREAD_NOTICES) == 0);
        CHECK(oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES) == 0);
        oca_model_free(&m);
    }
    {   /* The queue is bounded and drops the OLDEST: a burst costs the stalest
         * notice, never memory, and what survives is what just happened. */
        oca_model m; notice_fixture(&m);
        for (uint64_t i = 1; i <= OCA_MAX_THREAD_NOTICES + 5; i++)
            feed_reply(&m, i, 2, 1, "burst");
        size_t n = oca_model_thread_notify_take(&m, 0, 0, out, OCA_MAX_THREAD_NOTICES);
        CHECK(n == OCA_MAX_THREAD_NOTICES);
        CHECK(out[n - 1].message_id == OCA_MAX_THREAD_NOTICES + 5);
        CHECK(out[0].message_id == 6);
        oca_model_free(&m);
    }
    {   /* The Threads badge moves with the toast, rather than waiting for the
         * next LIST_THREADS to say so (REQ-062). */
        oca_model m; notice_fixture(&m);
        oca_ev e;
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_THREAD_SUMMARY; e.message_id = 500; e.channel_id = 10;
        e.author_id = 2; e.server_time = 10; e.reply_count = 1; e.unread_count = 0;
        e.following = 1; e.body = strdup("the root");
        oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        CHECK(oca_model_thread_unread(&m) == 0);
        feed_reply(&m, 1, 2, 1, "a reply");
        CHECK(oca_model_thread_unread(&m) == 1);
        oca_model_free(&m);
    }
}

/* What a channel's badge counts (REQ-284): the messages that would have
 * NOTIFIED, with the schedule and the pause left out. */
static void test_unread_counts_what_notifies(void) {
    {   /* Mark unread (REQ-235): the position goes back to a message, and what
         * lies past it counts again by the same rule -- my own and a deleted one
         * not. The daemon's READ_CURSOR naming ME moves it either way (another
         * device did it); naming someone else is only seen-by. */
        oca_model m; notice_fixture(&m);
        oca_channel *c = oca_model_channel(&m, 10);
        if (c) c->notify_level = OCW_NOTIFY_ALL;
        oca_ev e;
        const uint64_t authors[5] = { 2, 2, 1, 2, 2 };
        for (int i = 1; i <= 5; i++) {
            memset(&e, 0, sizeof e);
            e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = (uint64_t)i * 10;
            e.author_id = authors[i - 1]; e.server_time = 100 + i; e.body = strdup("words");
            oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        }
        oca_model_mark_read(&m, 10);
        CHECK(channel_unread(&m, 10) == 0);
        c = oca_model_channel(&m, 10);
        if (c) c->msgs[4].deleted = 1;               /* message 50 is gone */
        oca_model_set_read_marker(&m, 10, 10);         /* unread from 20 */
        CHECK(channel_unread(&m, 10) == 2);           /* 20 and 40: not mine (30), not 50 */
        c = oca_model_channel(&m, 10);
        CHECK(c && c->read_marker == 10);
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_READ_CURSOR; e.channel_id = 10; e.user_id = 1; e.message_id = 0;
        oca_model_apply(&m, &e);
        CHECK(channel_unread(&m, 10) == 3);           /* all of it: 10, 20, 40 */
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_READ_CURSOR; e.channel_id = 10; e.user_id = 2; e.message_id = 0;
        oca_model_apply(&m, &e);
        CHECK(channel_unread(&m, 10) == 3);           /* someone else's cursor: no change */
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_READ_CURSOR; e.channel_id = 10; e.user_id = 1; e.message_id = 50;
        oca_model_apply(&m, &e);
        CHECK(channel_unread(&m, 10) == 0);           /* read again elsewhere */
        oca_model_free(&m);
    }
    {   /* On MENTIONS, only the one that names me. Before REQ-284 this counted
         * every message and the daemon counted something else again. */
        oca_model m; notice_fixture(&m);
        oca_channel *c = oca_model_channel(&m, 10);
        CHECK(c != NULL);
        if (c) c->notify_level = OCW_NOTIFY_MENTIONS;
        oca_ev e;
        for (int i = 1; i <= 3; i++) {
            memset(&e, 0, sizeof e);
            e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = (uint64_t)i;
            e.author_id = 2; e.server_time = 100 + i;
            e.body = strdup(i == 2 ? "@alice look" : "chatter");
            oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        }
        CHECK(channel_unread(&m, 10) == 1);
        oca_model_free(&m);
    }
    {   /* Muted counts nothing, whatever the level says. */
        oca_model m; notice_fixture(&m);
        oca_channel *c = oca_model_channel(&m, 10);
        if (c) { c->notify_level = OCW_NOTIFY_ALL; c->muted = 1; }
        oca_ev e;
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 1; e.author_id = 2;
        e.server_time = 100; e.body = strdup("@alice look"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        CHECK(channel_unread(&m, 10) == 0);
        oca_model_free(&m);
    }
    {   /* A priority person pierces the level, exactly as they pierce a toast. */
        oca_model m; notice_fixture(&m);
        oca_channel *c = oca_model_channel(&m, 10);
        if (c) c->notify_level = OCW_NOTIFY_MENTIONS;
        m.n_pri_people = 1; m.pri_people[0] = 2;
        oca_ev e;
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 1; e.author_id = 2;
        e.server_time = 100; e.body = strdup("nothing special"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        CHECK(channel_unread(&m, 10) == 1);
        oca_model_free(&m);
    }
    {   /* My own messages never badge, and NONE passes nothing. */
        oca_model m; notice_fixture(&m);
        oca_channel *c = oca_model_channel(&m, 10);
        if (c) c->notify_level = OCW_NOTIFY_ALL;
        oca_ev e;
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 1; e.author_id = 1;
        e.server_time = 100; e.body = strdup("mine"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        CHECK(channel_unread(&m, 10) == 0);
        if (c) c->notify_level = OCW_NOTIFY_NONE;
        memset(&e, 0, sizeof e);
        e.type = OCA_EV_MESSAGE; e.channel_id = 10; e.message_id = 2; e.author_id = 2;
        e.server_time = 101; e.body = strdup("@alice look"); oca_model_apply(&m, &e); free(e.body); e.body = NULL;
        CHECK(channel_unread(&m, 10) == 0);
        oca_model_free(&m);
    }
    {   /* A thread reply badges the THREAD, never the channel: it is not in the
         * scroll, so a channel badge would point at something you cannot find
         * by opening it. */
        oca_model m; notice_fixture(&m);
        oca_channel *c = oca_model_channel(&m, 10);
        if (c) c->notify_level = OCW_NOTIFY_ALL;
        feed_reply(&m, 1, 2, 1, "a reply");
        CHECK(channel_unread(&m, 10) == 0);
        oca_model_free(&m);
    }
}


/* Who the To: field in New message may address (REQ-229). The rules are not
 * decoration: each one here is a message that would otherwise be refused after
 * the composer had already been emptied, or a channel joined by picking a name
 * out of an address list. */
static void tgt_user(oca_model *m, uint64_t id, const char *name, int disabled,
                     const char *full_name, const char *title) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_USER;
    e.user_id = id;
    e.body = strdup(name);
    e.status = OCW_ROLE_MEMBER;
    e.op = disabled;
    if (full_name) snprintf(e.pf_full_name, sizeof e.pf_full_name, "%s", full_name);
    if (title)     snprintf(e.pf_title, sizeof e.pf_title, "%s", title);
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body);
}

static void tgt_channel(oca_model *m, uint64_t id, const char *name, int archived, int joined) {
    oca_ev e;
    memset(&e, 0, sizeof e);
    e.type = OCA_EV_CHANNEL;
    e.channel_id = id;
    e.body = strdup(name);
    e.status = joined;
    e.op = 0;               /* an ordinary channel, not a DM */
    e.archived = (uint8_t)archived;
    oca_model_apply(m, &e); free(e.body); e.body = NULL;
    free(e.body);
}

static int tgt_has(const oca_model *m, const char *q, const char *name) {
    oca_target out[12];
    size_t n = oca_complete_targets(m, q, out, 12);
    for (size_t i = 0; i < n; i++)
        if (strcmp(out[i].name, name) == 0) return 1;
    return 0;
}

static void test_addressable_targets(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    tgt_user(&m, 1, "me", 0, NULL, NULL);
    tgt_user(&m, 2, "alice", 0, "Alice Aardvark", "Platform");
    tgt_user(&m, 3, "gene", 0, NULL, NULL);
    tgt_user(&m, 4, "ghost", 1, NULL, NULL);            /* removed by an admin */
    tgt_channel(&m, 10, "general", 0, 1);
    tgt_channel(&m, 11, "attic", 1, 1);                 /* archived: read-only */
    tgt_channel(&m, 12, "strangers", 0, 0);             /* public, never joined */

    CHECK(tgt_has(&m, "ali", "alice"));
    CHECK(!tgt_has(&m, "me", "me"));                    /* never yourself */
    CHECK(!tgt_has(&m, "gho", "ghost"));                /* a removed account */
    CHECK(tgt_has(&m, "gen", "general"));
    CHECK(!tgt_has(&m, "att", "attic"));                /* archived is read-only */
    CHECK(!tgt_has(&m, "str", "strangers"));            /* picking is not joining */

    /* The sigil SELECTS. "#gen" means the channel, not the person called gene,
     * which is what it means in the composer and everywhere else. */
    CHECK(tgt_has(&m, "#gen", "general"));
    CHECK(!tgt_has(&m, "#gen", "gene"));
    CHECK(tgt_has(&m, "@gen", "gene"));
    CHECK(!tgt_has(&m, "@gen", "general"));

    /* A colleague is findable by the name they are known by, and by the title the
     * row already prints beside it -- not only by the handle they log in with. */
    CHECK(tgt_has(&m, "Aardvark", "alice"));
    CHECK(tgt_has(&m, "Platform", "alice"));

    oca_model_free(&m);
}

/* The device key (ARCH-113): made once and kept beside the token, the same one
 * read back, a version 2 entry upgraded in place, and forgotten with the
 * session. */
static void test_device_key(void) {
    mock_reset();
    ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    oca_store *s = oca_store_open("ignored");
    CHECK(s != NULL);
    if (!s) return;
    oca_store_set_secret(s, &sec);
    uint8_t sk[32], pk[32], sk2[32], pk2[32], pkc[32];
    CHECK(oca_store_device_key(s, "acme:443", sk, pk) == 1);
    CHECK(ocx_x25519_public(sk, pkc) == 0 && memcmp(pkc, pk, 32) == 0);
    CHECK(oca_store_device_key(s, "acme:443", sk2, pk2) == 1);
    CHECK(memcmp(sk, sk2, 32) == 0 && memcmp(pk, pk2, 32) == 0);
    CHECK(mock_ver_of("acme:443") == OCA_STORE_ENTRY_VERSION);

    /* The people of private DMs (PRIVATE-DM.md §5): the first key is remembered,
     * the same is known, a different one is reported and changes nothing until
     * accepted; sixteen are kept, the oldest dropped; a logout forgets them. */
    uint8_t f1[OCA_STORE_PEER_FP], f2[OCA_STORE_PEER_FP];
    memset(f1, 1, sizeof f1); memset(f2, 2, sizeof f2);
    CHECK(oca_store_peer_check(s, "acme:443", 77, f1) == 0);
    CHECK(oca_store_peer_check(s, "acme:443", 77, f1) == 1);
    CHECK(oca_store_peer_check(s, "acme:443", 77, f2) == 2);
    CHECK(oca_store_peer_check(s, "acme:443", 77, f1) == 1);
    oca_store_peer_accept(s, "acme:443", 77, f2);
    CHECK(oca_store_peer_check(s, "acme:443", 77, f2) == 1);
    for (uint64_t u = 100; u < 116; u++) oca_store_peer_accept(s, "acme:443", u, f1);
    CHECK(oca_store_peer_check(s, "acme:443", 100, f1) == 1);
    CHECK(oca_store_peer_check(s, "acme:443", 77, f2) == 0);     /* the oldest went: first again */
    CHECK(oca_store_device_key(s, "acme:443", sk2, pk2) == 1 && memcmp(sk, sk2, 32) == 0);   /* untouched */
    CHECK(oca_store_peer_check(NULL, "acme:443", 77, f1) == -1);
    /* Another workspace, another key. */
    CHECK(oca_store_device_key(s, "other:443", sk2, pk2) == 1 && memcmp(pk, pk2, 32) != 0);
    /* Signing out forgets it: the next one is new. */
    uint8_t tok[OCW_SESSION_TOKEN_LEN] = { 1 };
    oca_store_save_session(s, "acme:443", tok, 0, "dana");
    oca_store_clear_session(s, "acme:443");
    CHECK(oca_store_device_key(s, "acme:443", sk2, pk2) == 1 && memcmp(pk, pk2, 32) != 0);
    CHECK(oca_store_peer_check(s, "acme:443", 100, f2) == 0);   /* and the peers went with the account */
    /* No credential store: a key for this session only. */
    oca_store *none = oca_store_open("ignored");
    CHECK(oca_store_device_key(none, "acme:443", sk2, pk2) == 0);
    oca_store_close(none);
    oca_store_close(s);
}

/* The pairing the net thread promises (REQ-058, ARCH-115), one frame at a time,
 * which no real socket can show: it delivers a message and its ACTION in one
 * read. A live message -- its attachments and forward with it -- is held until
 * its ACTION and handed over with the action on it; anything unrelated releases
 * it unpaired; an ACTION for something not held stands on its own. */
static size_t frame_of_broadcast(uint8_t *buf, size_t cap, uint64_t mid, const char *body, int with_file) {
    ocw_wbuf w; ocw_wbuf_init(&w, buf, cap);
    ocw_broadcast b = { mid, 1, 42, 1000, OCW_MSG_KIND_MESSAGE, ocw_slice_str(body), 0, {{0}}, {0}, 0, 0, 0, {0}, {0} };
    if (with_file) {
        b.n_attach = 1;
        b.attach[0].id = 9;
        b.attach[0].filename = ocw_slice_str("a.txt");
        b.attach[0].mime = ocw_slice_str("text/plain");
        b.attach[0].size = 3;
    }
    b.author_name = ocw_slice_str("");
    return ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &b) == OCW_OK ? w.len : 0;
}
static size_t frame_of_action(uint8_t *buf, size_t cap, uint64_t mid, uint32_t start, uint32_t len) {
    ocw_wbuf w; ocw_wbuf_init(&w, buf, cap);
    ocw_action a = { mid, 1, 42, ocw_slice_str(""), start, len };
    return ocw_encode_action(&w, OCW_PROTOCOL_VERSION, &a) == OCW_OK ? w.len : 0;
}
static size_t frame_of_forward(uint8_t *buf, size_t cap, uint64_t mid) {
    ocw_wbuf w; ocw_wbuf_init(&w, buf, cap);
    ocw_forward fw = { mid, 1, 1, 5, 42, ocw_slice_str("x"), 0, ocw_slice_str(""), 0 };
    return ocw_encode_forward(&w, OCW_PROTOCOL_VERSION, &fw) == OCW_OK ? w.len : 0;
}
static size_t frame_of_meta(uint8_t *buf, size_t cap, uint64_t mid) {
    ocw_wbuf w; ocw_wbuf_init(&w, buf, cap);
    ocw_thread_meta tm = { .message_id = mid, .reply_count = 2, .last_reply_at = 2000 };
    return ocw_encode_thread_meta(&w, OCW_PROTOCOL_VERSION, &tm) == OCW_OK ? w.len : 0;
}

/* A thread's repliers reach the parent from THREAD_META (REQ-060): through
 * the frame layer into the model, live as well as in backfill, and a stale
 * frame -- a backfill's, behind a live one -- changes nothing. */
static size_t frame_of_meta_repliers(uint8_t *buf, size_t cap, uint64_t mid, uint32_t count,
                                     uint64_t last, uint8_t n, uint64_t a, uint64_t b, uint64_t c) {
    ocw_wbuf w; ocw_wbuf_init(&w, buf, cap);
    ocw_thread_meta tm = { .message_id = mid, .reply_count = count, .last_reply_at = last,
                          .n_repliers = n, .repliers = { a, b, c } };
    return ocw_encode_thread_meta(&w, OCW_PROTOCOL_VERSION, &tm) == OCW_OK ? w.len : 0;
}

static void apply_meta_frame(oca_model *m, oca_net_frames *f, oca_queue *q, const uint8_t *buf, size_t n) {
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    oca_ev *e = oca_queue_try_pop(q);
    CHECK(e && e->type == OCA_EV_THREAD_META);
    if (e) { oca_model_apply(m, e); oca_ev_free(e); }
}

static void test_thread_meta_live(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 40; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.body = strdup("room");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    memset(&e, 0, sizeof e); e.type = OCA_EV_MESSAGE; e.channel_id = 40; e.message_id = 100; e.author_id = 1;
    e.body = strdup("the parent");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;

    oca_queue q; oca_queue_init(&q);
    oca_net_frames *f = oca_net_frames_new(&q);
    CHECK(f != NULL);
    uint8_t buf[256];
    const oca_channel *c = oca_model_channel(&m, 40);
    const oca_msg *p = c && c->n_msgs ? &c->msgs[0] : NULL;
    CHECK(p && p->message_id == 100 && p->reply_count == 0 && p->n_repliers == 0);

    /* A reply is posted: the count, its time and who replied. */
    apply_meta_frame(&m, f, &q, buf, frame_of_meta_repliers(buf, sizeof buf, 100, 4, 5000, 3, 9, 8, 7));
    CHECK(p && p->reply_count == 4 && p->last_reply_at == 5000 && p->n_repliers == 3 &&
          p->repliers[0] == 9 && p->repliers[1] == 8 && p->repliers[2] == 7);

    /* A backfill's frame from before it arrives late: nothing moves back. */
    apply_meta_frame(&m, f, &q, buf, frame_of_meta_repliers(buf, sizeof buf, 100, 3, 4000, 2, 8, 7, 0));
    CHECK(p && p->reply_count == 4 && p->last_reply_at == 5000 && p->n_repliers == 3 && p->repliers[0] == 9);

    /* The newest reply is deleted: same count and time, the repliers anew. */
    apply_meta_frame(&m, f, &q, buf, frame_of_meta_repliers(buf, sizeof buf, 100, 4, 5000, 2, 8, 7, 0));
    CHECK(p && p->reply_count == 4 && p->n_repliers == 2 && p->repliers[0] == 8 && p->repliers[1] == 7);

    oca_net_frames_free(f);
    oca_model_free(&m);
}

/* An app's post under another name and icon (docs/details/APPS.md §7.3):
 * the frames' name and icon held on the message and on the message only one
 * person sees; and what stands for its author -- a
 * catalogue emoji, the workspace's own, or the author's avatar for an
 * address, an emoji nobody knows and none. */
static void test_author_face(void) {
    oca_model m; oca_model_init(&m);
    m.user_id = 1;
    oca_ev e;
    memset(&e, 0, sizeof e); e.type = OCA_EV_CHANNEL; e.channel_id = 40; e.status = 1; e.op = OCW_CHANNEL_KIND;
    e.body = strdup("room");
    oca_model_apply(&m, &e); free(e.body); e.body = NULL;
    oca_ev b; memset(&b, 0, sizeof b); b.type = OCA_EV_EMOJI_BEGIN; oca_model_apply(&m, &b);
    emoji_ev(&m, "shipit", 11, NULL);

    oca_queue q; oca_queue_init(&q);
    oca_net_frames *f = oca_net_frames_new(&q);
    CHECK(f != NULL);
    if (!f) { oca_model_free(&m); return; }
    static uint8_t buf[2048];
    ocw_wbuf w;
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_broadcast bc = { 200, 40, 42, 1000, OCW_MSG_KIND_MESSAGE, ocw_slice_str("status"), 0, {{0}}, ocw_slice_str("Ops Bot"),
                         0, 0, 0, {0}, ocw_slice_str(":fire:") };
    CHECK(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &bc) == OCW_OK && oca_net_frames_push(f, buf, w.len) == 0);
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_ephemeral ep = { 7, 40, 42, 1001, 0, ocw_slice_str("only you"), ocw_slice_str(""), ocw_slice_str("Ops Bot"),
                         ocw_slice_str("https://img.example/i.png") };
    CHECK(ocw_encode_ephemeral(&w, OCW_PROTOCOL_VERSION, &ep) == OCW_OK && oca_net_frames_push(f, buf, w.len) == 0);
    for (oca_ev *x; (x = oca_queue_try_pop(&q)) != NULL;) { oca_model_apply(&m, x); oca_ev_free(x); }

    const oca_channel *c = oca_model_channel(&m, 40);
    const oca_msg *msg = c && c->n_msgs ? &c->msgs[c->n_msgs - 1] : NULL;
    CHECK(msg && msg->message_id == 200 && !strcmp(msg->author_name, "Ops Bot") && !strcmp(msg->author_icon, ":fire:"));
    const char *glyph = NULL;
    uint64_t custom = 0;
    CHECK(msg && oca_msg_face(&m, msg, &glyph, &custom) == 1 && glyph && !strcmp(glyph, oca_emoji_by_name("fire")) && custom == 0);
    const oca_ephemeral *eph = oca_model_ephemeral(&m, 40);
    CHECK(eph && !strcmp(eph->author_name, "Ops Bot") && !strcmp(eph->author_icon, "https://img.example/i.png"));

    oca_msg o;
    memset(&o, 0, sizeof o);
    snprintf(o.author_icon, sizeof o.author_icon, ":shipit:");
    CHECK(oca_msg_face(&m, &o, &glyph, &custom) == 1 && glyph == NULL && custom == 11);
    snprintf(o.author_icon, sizeof o.author_icon, "https://img.example/i.png");
    CHECK(oca_msg_face(&m, &o, &glyph, &custom) == 0 && glyph == NULL && custom == 0);
    snprintf(o.author_icon, sizeof o.author_icon, ":nobody_knows_this:");
    CHECK(oca_msg_face(&m, &o, &glyph, &custom) == 0);
    o.author_icon[0] = '\0';
    CHECK(oca_msg_face(&m, &o, &glyph, &custom) == 0);

    oca_net_frames_free(f);
    oca_model_free(&m);
}

/* A paste is offered as a snippet (REQ-226) past 40 lines or 4 KiB, and not
 * past 1 MiB, which no snippet can hold. A trailing newline is not a line. */
static void test_snippet_offer(void) {
    static char buf[OCW_SNIPPET_MAX_SIZE + 2];
    size_t n = 0;
    for (int i = 0; i < 40; i++) n += (size_t)snprintf(buf + n, sizeof buf - n, "line %d\n", i);
    CHECK(!oca_snippet_offer(buf, n));                      /* 40 lines, the last newline-ended */
    n += (size_t)snprintf(buf + n, sizeof buf - n, "one more");
    CHECK(oca_snippet_offer(buf, n));                       /* 41 */
    memset(buf, 'a', 4096);
    CHECK(!oca_snippet_offer(buf, 4096));
    CHECK(oca_snippet_offer(buf, 4097));                    /* one line, but long */
    memset(buf, 'a', sizeof buf);
    CHECK(!oca_snippet_offer(buf, OCW_SNIPPET_MAX_SIZE + 1));
    CHECK(!oca_snippet_offer(NULL, 0) && !oca_snippet_offer("", 0));
}

static void test_action_pairing(void) {
    oca_queue q; oca_queue_init(&q);
    oca_net_frames *f = oca_net_frames_new(&q);
    CHECK(f != NULL);
    uint8_t buf[1024]; size_t n;
    oca_ev *e;

    /* A message with a file, then its forward: nothing yet. */
    n = frame_of_broadcast(buf, sizeof buf, 100, "/me waves", 1);
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    CHECK(oca_queue_try_pop(&q) == NULL);
    n = frame_of_forward(buf, sizeof buf, 100);
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    CHECK(oca_queue_try_pop(&q) == NULL);
    /* Its ACTION: the message first, the action on it, then what waited. */
    n = frame_of_action(buf, sizeof buf, 100, 4, 5);
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    e = oca_queue_try_pop(&q);
    CHECK(e && e->type == OCA_EV_MESSAGE && e->message_id == 100 && e->action_known &&
          e->action && e->action_start == 4 && e->action_len == 5);
    oca_ev_free(e);
    e = oca_queue_try_pop(&q);
    CHECK(e && e->type == OCA_EV_ATTACHMENT && e->message_id == 100);
    oca_ev_free(e);
    e = oca_queue_try_pop(&q);
    CHECK(e && e->type == OCA_EV_FORWARD && e->message_id == 100);
    oca_ev_free(e);
    CHECK(oca_queue_try_pop(&q) == NULL);

    /* "Not an action" pairs the same way. */
    n = frame_of_broadcast(buf, sizeof buf, 101, "hello", 0);
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    CHECK(oca_queue_try_pop(&q) == NULL);
    n = frame_of_action(buf, sizeof buf, 101, 0, 0);
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    e = oca_queue_try_pop(&q);
    CHECK(e && e->type == OCA_EV_MESSAGE && e->message_id == 101 && e->action_known && !e->action);
    oca_ev_free(e);
    CHECK(oca_queue_try_pop(&q) == NULL);

    /* A replay's message is followed by something else: released unpaired,
     * and the other frame after it, in order. */
    n = frame_of_broadcast(buf, sizeof buf, 102, "/me old", 0);
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    n = frame_of_meta(buf, sizeof buf, 102);
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    e = oca_queue_try_pop(&q);
    CHECK(e && e->type == OCA_EV_MESSAGE && e->message_id == 102 && !e->action_known);
    oca_ev_free(e);
    e = oca_queue_try_pop(&q);
    CHECK(e && e->type == OCA_EV_THREAD_META);
    oca_ev_free(e);
    /* ...and its action arrives later on its own. */
    n = frame_of_action(buf, sizeof buf, 102, 4, 3);
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    e = oca_queue_try_pop(&q);
    CHECK(e && e->type == OCA_EV_ACTION && e->message_id == 102 && e->action && e->action_len == 3);
    oca_ev_free(e);

    /* An ACTION for another message releases what is held, then stands alone. */
    n = frame_of_broadcast(buf, sizeof buf, 103, "x", 0);
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    n = frame_of_action(buf, sizeof buf, 99, 4, 1);
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    e = oca_queue_try_pop(&q);
    CHECK(e && e->type == OCA_EV_MESSAGE && e->message_id == 103 && !e->action_known);
    oca_ev_free(e);
    e = oca_queue_try_pop(&q);
    CHECK(e && e->type == OCA_EV_ACTION && e->message_id == 99);
    oca_ev_free(e);

    /* Both in one read pair just the same; and a hold still open when the
     * connection goes is handed on as it stands. */
    size_t n1 = frame_of_broadcast(buf, sizeof buf, 104, "/me two", 0);
    size_t n2 = frame_of_action(buf + n1, sizeof buf - n1, 104, 4, 3);
    CHECK(n1 && n2 && oca_net_frames_push(f, buf, n1 + n2) == 0);
    e = oca_queue_try_pop(&q);
    CHECK(e && e->type == OCA_EV_MESSAGE && e->message_id == 104 && e->action && e->action_len == 3);
    oca_ev_free(e);
    n = frame_of_broadcast(buf, sizeof buf, 105, "left", 0);
    CHECK(n && oca_net_frames_push(f, buf, n) == 0);
    CHECK(oca_queue_try_pop(&q) == NULL);
    oca_net_frames_free(f);
    e = oca_queue_try_pop(&q);
    CHECK(e && e->type == OCA_EV_MESSAGE && e->message_id == 105);
    oca_ev_free(e);
    CHECK(oca_queue_try_pop(&q) == NULL);
    oca_queue_destroy(&q);
}

/* ---- the stepped client: the test plays the daemon ------------------------
 * A client whose connection runs on the test's own thread
 * (oca_client_seam_start_stepped): what a daemon would send is fed to it as frames,
 * each step runs one turn of its connection and folds what arrived into the
 * model, and what it wrote is read back frame by frame. No socket, no TLS, no
 * thread: each test below starts its own, signed in as dana, with the state it
 * needs fed in. */

#define SC_MAX_FRAMES 512
typedef struct {
    oca_client *cl;
    oca_net    *net;
    uint8_t   *fr[SC_MAX_FRAMES];   /* what the client wrote and the test has not read */
    size_t     frn[SC_MAX_FRAMES];
    int        n_fr;
    ocw_framebuf fb;
    uint8_t    cur[OCW_MAX_FRAME_SIZE];   /* the frame sc_read last returned */
} stc;

/* The frames the client wrote since the last look, split and kept in order. */
static void sc_pull(stc *s) {
    uint8_t *out = NULL;
    size_t n = oca_net_step_take(s->net, &out);
    if (n) CHECK(ocw_framebuf_push(&s->fb, out, n) == 0);
    free(out);
    const uint8_t *f; size_t fl;
    while (ocw_framebuf_next(&s->fb, &f, &fl) == 1 && s->n_fr < SC_MAX_FRAMES) {
        s->fr[s->n_fr] = malloc(fl);
        if (!s->fr[s->n_fr]) break;
        memcpy(s->fr[s->n_fr], f, fl);
        s->frn[s->n_fr++] = fl;
    }
}

static uint16_t frame_type(const uint8_t *f, size_t n) {
    ocw_header h; ocw_rbuf p;
    return ocw_parse_frame(f, n, &h, &p) == OCW_OK ? h.msg_type : 0;
}

/* The first frame of `type` the client wrote and the test has not read: 1,
 * with its payload in `p` (valid until the next sc_read), or 0 if it wrote
 * none. Frames of other types before it are left to be read. */
static int sc_read(stc *s, uint16_t type, ocw_rbuf *p) {
    sc_pull(s);
    for (int i = 0; i < s->n_fr; i++) {
        if (frame_type(s->fr[i], s->frn[i]) != type) continue;
        size_t n = s->frn[i];
        memcpy(s->cur, s->fr[i], n);
        free(s->fr[i]);
        memmove(s->fr + i, s->fr + i + 1, (size_t)(s->n_fr - i - 1) * sizeof s->fr[0]);
        memmove(s->frn + i, s->frn + i + 1, (size_t)(s->n_fr - i - 1) * sizeof s->frn[0]);
        s->n_fr--;
        ocw_header h;
        return ocw_parse_frame(s->cur, n, &h, p) == OCW_OK;
    }
    return 0;
}

/* How many frames of `type` the client wrote that are not read yet. */
static int sc_count(stc *s, uint16_t type) {
    sc_pull(s);
    int n = 0;
    for (int i = 0; i < s->n_fr; i++) n += frame_type(s->fr[i], s->frn[i]) == type;
    return n;
}

/* Forget what the client wrote so far. */
static void sc_drop(stc *s) {
    sc_pull(s);
    for (int i = 0; i < s->n_fr; i++) free(s->fr[i]);
    s->n_fr = 0;
}

static const oca_model *sc_model(stc *s) { return oca_client_model(s->cl); }

/* One turn of the client's connection, and what it brought folded in. */
static int sc_step(stc *s) { return oca_client_step(s->cl); }

static uint8_t g_feed[OCW_MAX_FRAME_SIZE];
static void sc_feed_frame(stc *s, size_t n) {
    CHECK(n > 0);
    if (n) oca_net_step_feed(s->net, g_feed, n);
}
/* Feed one frame the daemon would send: `enc` (an ocw_encode_*) of `m`. */
#define FEED(s, enc, m) do {                                                   \
        ocw_wbuf w_; ocw_wbuf_init(&w_, g_feed, sizeof g_feed);                  \
        sc_feed_frame((s), enc(&w_, OCW_PROTOCOL_VERSION, (m)) == OCW_OK ? w_.len : 0); \
    } while (0)
/* Feed it, and step the client once so it is read. */
#define FEED_STEP(s, enc, m) do { FEED(s, enc, m); sc_step(s); } while (0)

/* What a sign-in brings back, for the client to present (the browser's token
 * and the verifier it began with). */
static const oca_signin_result SC_SIGNIN = { "local", "verifier-of-the-sign-in", "token-from-the-sign-in", NULL };

/* The session token the daemon issues on signing in (sc_start_as). */
static const uint8_t SC_SESSION[OCW_SESSION_TOKEN_LEN] = { 7, 7, 7 };

/* The daemon's half of the handshake: WELCOME and an AUTH_CHALLENGE offering
 * local accounts (sc_feed_hello); then, signing in, AUTH_OK for `uid` --
 * with `token` as the session it issues, or none. */
static void sc_feed_hello(stc *s) {
    ocw_wbuf w; ocw_wbuf_init(&w, g_feed, sizeof g_feed);
    ocw_welcome wel = { OCW_PROTOCOL_VERSION, 1000 };
    sc_feed_frame(s, ocw_encode_welcome(&w, &wel) == OCW_OK ? w.len : 0);
    ocw_auth_challenge ch;
    memset(&ch, 0, sizeof ch);
    ch.n_sources = 1;
    ch.sources[0].id = ocw_slice_str(OCW_SOURCE_ID_LOCAL);
    ch.sources[0].kind = OCW_SOURCE_LOCAL;
    ch.sources[0].label = ocw_slice_str("Password");
    FEED(s, ocw_encode_auth_challenge, &ch);
}
static void sc_feed_signin(stc *s, uint64_t uid, uint8_t role, const uint8_t *token) {
    sc_feed_hello(s);
    ocw_auth_ok ok = { uid, role, 0, { token, token ? OCW_SESSION_TOKEN_LEN : 0 } };
    FEED(s, ocw_encode_auth_ok, &ok);
}

/* A channel, as CHANNEL_LIST or CHANNEL_INFO tells it. */
static void sc_feed_channel(stc *s, uint64_t id, const char *name, uint8_t kind, uint64_t peer) {
    ocw_channel_list_entry e;
    memset(&e, 0, sizeof e);
    e.channel_id = id; e.name = ocw_slice_str(name); e.is_public = kind == OCW_CHANNEL_KIND;
    e.joined = 1; e.kind = kind; e.peer_id = peer;
    e.topic = ocw_slice_str(""); e.preview = ocw_slice_str("");
    ocw_channel_list l = { 1, &e };
    FEED(s, ocw_encode_channel_list, &l);
}

/* The workspace's people: dana (2, the owner), erik (3), faye (4). */
#define DANA 2u
#define ERIK 3u
#define FAYE 4u
static void sc_feed_users(stc *s) {
    static const char *names[3] = { "dana", "erik", "faye" };
    ocw_user_list_entry u[3];
    memset(u, 0, sizeof u);
    for (int i = 0; i < 3; i++) {
        u[i].user_id = DANA + (uint64_t)i;
        u[i].role = i == 0 ? OCW_ROLE_OWNER : OCW_ROLE_MEMBER;
        u[i].display_name = ocw_slice_str(names[i]);
        u[i].email = u[i].title = u[i].timezone = u[i].status_emoji = u[i].status_text = ocw_slice_str("");
        u[i].full_name = u[i].pronouns = u[i].voice_id = u[i].ooo_message = ocw_slice_str("");
    }
    ocw_user_list l = { 3, u };
    FEED(s, ocw_encode_user_list, &l);
}

/* The name the daemon gives an author on what it fans out: one of the three. */
static const char *sc_name(uint64_t uid) {
    return uid == DANA ? "dana" : uid == ERIK ? "erik" : uid == FAYE ? "faye" : "";
}

/* A message as the daemon fans it out: the BROADCAST, and the ACTION every
 * live message is followed by. */
static void sc_feed_bc(stc *s, ocw_broadcast *b) {
    if (!b->author_name.ptr) b->author_name = ocw_slice_str(sc_name(b->author_id));
    if (!b->via.ptr) b->via = ocw_slice_str("");
    if (!b->server_time) b->server_time = 1000 + b->message_id;
    FEED(s, ocw_encode_broadcast, b);
    ocw_action a = { b->message_id, b->channel_id, b->author_id, ocw_slice_str(""), 0, 0 };
    FEED(s, ocw_encode_action, &a);
}
static void sc_feed_msg(stc *s, uint64_t mid, uint64_t cid, uint64_t author, const char *body) {
    ocw_broadcast b;
    memset(&b, 0, sizeof b);
    b.message_id = mid; b.channel_id = cid; b.author_id = author;
    b.kind = OCW_MSG_KIND_MESSAGE; b.body = ocw_slice_str(body);
    sc_feed_bc(s, &b);
}

/* A client signed in as `uid` on a stepped connection, the daemon's answer to
 * the sign-in fed and read: channel 1 ("general") and the people. What it
 * wrote on the way is left to be read. */
static stc *sc_start_as(uint64_t uid, uint8_t role, const char *store, ocp_secret *secret) {
    stc *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    ocw_framebuf_init(&s->fb);
    s->cl = oca_client_seam_start_stepped(NULL, "127.0.0.1", 7000, &SC_SIGNIN, 0, store, secret, 1, NULL);
    CHECK(s->cl != NULL);
    if (!s->cl) { free(s); return NULL; }
    s->net = oca_client_net(s->cl);

    sc_feed_signin(s, uid, role, SC_SESSION);
    sc_feed_channel(s, 1, "general", OCW_CHANNEL_KIND, 0);
    sc_feed_users(s);
    sc_step(s);
    return s;
}
static stc *sc_start(void) { return sc_start_as(DANA, OCW_ROLE_OWNER, NULL, NULL); }

static void sc_stop(stc *s) {
    if (!s) return;
    sc_drop(s);                 /* what it wrote, read while the connection is there */
    oca_client_stop(s->cl);
    ocw_framebuf_free(&s->fb);
    free(s);
}

/* Signing in on the connection: the client says HELLO, presents what the
 * sign-in brought back, and asks for what a session starts from -- the
 * channels, the people, its drafts and scheduled messages, and a backfill from
 * its read positions -- and refreshes the UTC offset it keeps on the daemon
 * (ARCH-103), which it says nothing else about. The model is connected and
 * signed in as the user AUTH_OK named, with channel 1 and the roster. */
static void test_signin_frames(void) {
    /* +05:30: not zero and not a whole hour, so neither a default nor a
     * truncation produces it by accident. */
    stc *s = sc_start();
    if (!s) return;
    const oca_model *m = sc_model(s);
    CHECK(m->authed && m->user_id == DANA);
    CHECK(m->connected);
    ocw_rbuf p;
    CHECK(sc_read(s, OCW_MSG_HELLO, &p));
    {
        ocw_auth a;
        CHECK(sc_read(s, OCW_MSG_AUTH, &p) && ocw_decode_auth(&p, &a) == OCW_OK);
        CHECK(a.method == OCW_AUTH_OIDC && a.credential.len == strlen(SC_SIGNIN.token) &&
              memcmp(a.credential.ptr, SC_SIGNIN.token, a.credential.len) == 0 &&
              a.proof.len == strlen(SC_SIGNIN.verifier));
    }
    {
        int expect = ocs_utc_offset_min();
        CHECK(expect == 330);          /* Asia/Kolkata, per the TZ the suite set */
        ocw_set_tz_offset tz;
        CHECK(sc_read(s, OCW_MSG_SET_TZ_OFFSET, &p) && ocw_decode_set_tz_offset(&p, &tz) == OCW_OK);
        CHECK(tz.tz_offset_min == expect);
    }
    CHECK(sc_count(s, OCW_MSG_LIST_CHANNELS) == 1 && sc_count(s, OCW_MSG_LIST_USERS) == 1);
    CHECK(sc_count(s, OCW_MSG_LIST_DRAFTS) == 1 && sc_count(s, OCW_MSG_LIST_SCHEDULED) == 1);
    CHECK(sc_count(s, OCW_MSG_LIST_FILE_FOLDERS) == 1);      /* my folders (REQ-143), every sign-in */
    {
        /* A cold client has no cursor: the daemon resumes from its read positions. */
        ocw_cursor cur[4]; uint16_t nc = 99;
        CHECK(sc_read(s, OCW_MSG_BACKFILL_REQUEST, &p) && ocw_decode_backfill_request(&p, cur, 4, &nc) == OCW_OK);
        CHECK(nc == 0);
    }
    CHECK(oca_model_channel((oca_model *)m, 1) != NULL);
    /* The roster loads after auth: dana resolves erik (and faye) by name. */
    uint64_t eid = oca_model_user_id(m, "erik");
    CHECK(eid == ERIK && strcmp(oca_model_user_name(m, eid), "erik") == 0);
    CHECK(oca_model_user_id(m, "faye") == FAYE);
    sc_stop(s);
}

/* A send: the client writes SEND for the channel, and keeps it in its
 * outbox until the daemon acknowledges it; the BROADCAST that comes back is the
 * message, in the sender's own model, never unread for her. One from someone
 * else counts unread, and carries its author's name. */
static void test_send_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    oca_client_send(s->cl, 1, "hello from the core");
    sc_step(s);
    ocw_rbuf p; ocw_send snd;
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK);
    CHECK(snd.channel_id == 1 && snd.body.len == strlen("hello from the core") &&
          memcmp(snd.body.ptr, "hello from the core", snd.body.len) == 0);
    CHECK(oca_client_outbox_pending(s->cl) == 1);
    ocw_send_ack ack; memset(&ack, 0, sizeof ack);
    memcpy(ack.idem, snd.idem, OCW_IDEM_SIZE);
    ack.channel_id = 1; ack.message_id = 100;
    sc_feed_msg(s, 100, 1, DANA, "hello from the core");
    FEED_STEP(s, ocw_encode_send_ack, &ack);
    const oca_model *m = sc_model(s);
    CHECK(channel_has_body(m, 1, "hello from the core"));
    CHECK(channel_unread(m, 1) == 0);
    CHECK(oca_client_outbox_pending(s->cl) == 0);
    /* erik's, live: unread, and named for him. */
    sc_feed_msg(s, 101, 1, ERIK, "hello back");
    sc_step(s);
    CHECK(channel_has_body(m, 1, "hello back") && channel_unread(m, 1) == 1);
    CHECK(channel_has_named(m, 1, "hello back", "erik"));
    sc_stop(s);
}

/* CHANNEL_INFO for channel `id`, made by `who`. */
static void sc_feed_made(stc *s, uint64_t id, const char *name, uint64_t who) {
    static ocw_channel_info ci;
    memset(&ci, 0, sizeof ci);
    ci.channel_id = id; ci.kind = OCW_CHANNEL_KIND; ci.name = ocw_slice_str(name); ci.is_public = 1;
    ci.joined = 1; ci.topic = ocw_slice_str(""); ci.creator_id = who;
    FEED_STEP(s, ocw_encode_channel_info, &ci);
}

/* A channel asked for has one answer: made, refused and why, or the connection lost first.
 * However long it takes, and nothing else that arrives meanwhile is taken for it. */
static void test_channel_made(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    oca_client_create_channel(s->cl, "apollo");
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_CREATE_CHANNEL) == 1 && m->made_seq == 0);
    sc_feed_made(s, 70, "apollo-old", DANA);                        /* another of mine, changed */
    sc_feed_made(s, 71, "apollo", ERIK);                            /* not one I made */
    uint8_t seven[8] = { 0, 0, 0, 0, 0, 0, 0, 7 }, none[8] = { 0 };
    ocw_error other = { OCW_ERR_INVALID_CHANNEL, 0, { seven, 8 }, ocw_slice_str("no") };
    FEED_STEP(s, ocw_encode_error, &other);                         /* a refusal that names a channel */
    ocs_clock_advance(24u * 3600u * 1000u);
    sc_step(s);
    CHECK(m->made_seq == 0);
    sc_feed_made(s, 72, "apollo", DANA);
    CHECK(m->made_seq == 1 && m->made_channel == 72 && !strcmp(m->made_name, "apollo") && oca_model_channel((oca_model *)m, 72));
    sc_feed_made(s, 72, "apollo", DANA);                            /* told of again: answered once */
    CHECK(m->made_seq == 1);
    /* Two at once, answered in order: the first refused, the second made. */
    oca_client_create_channel(s->cl, "taken");
    oca_client_create_channel(s->cl, "free");
    sc_step(s);
    ocw_error er = { OCW_ERR_CHANNEL_EXISTS, 0, { none, 8 }, ocw_slice_str("no") };
    FEED_STEP(s, ocw_encode_error, &er);
    CHECK(m->made_seq == 2 && !m->made_channel && m->made_code == OCW_ERR_CHANNEL_EXISTS && !strcmp(m->made_name, "taken"));
    CHECK(m->last_error_code == OCW_ERR_CHANNEL_EXISTS);            /* and said, as any refusal is */
    sc_feed_made(s, 73, "free", DANA);
    CHECK(m->made_seq == 3 && m->made_channel == 73);
    oca_client_create_channel(s->cl, "cut off");
    sc_step(s);
    oca_net_step_close(s->net);
    sc_step(s);
    CHECK(m->made_seq == 4 && !m->made_channel && !m->made_code && !strcmp(m->made_name, "cut off"));
    sc_stop(s);
}

/* A message sent to be pinned is pinned once, as the message the daemon says it is, when it
 * says so; sent again after a lost connection, it is pinned then. An ordinary one is not. */
static void test_send_pinned(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    oca_client_send_pinned(s->cl, 1, "read this first");
    oca_client_send(s->cl, 1, "read this first");
    sc_step(s);
    ocw_rbuf p; ocw_send snd; ocw_pin pn;
    ocw_send_ack ack[2]; memset(ack, 0, sizeof ack);
    for (int i = 0; i < 2; i++) {
        CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK);
        memcpy(ack[i].idem, snd.idem, OCW_IDEM_SIZE);
        ack[i].channel_id = 1; ack[i].message_id = 200 + (uint64_t)i;
    }
    ocs_clock_advance(24u * 3600u * 1000u);
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_PIN) == 0);
    FEED_STEP(s, ocw_encode_send_ack, &ack[1]);
    CHECK(sc_count(s, OCW_MSG_PIN) == 0);                            /* the same words, not the same message */
    /* Lost before it was acknowledged: sent again, pinned there. */
    oca_net_step_close(s->net);
    sc_step(s);
    sc_drop(s);
    sc_feed_signin(s, DANA, OCW_ROLE_OWNER, NULL);
    oca_client_reconnect(s->cl);
    sc_step(s);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK && memcmp(snd.idem, ack[0].idem, OCW_IDEM_SIZE) == 0);
    FEED_STEP(s, ocw_encode_send_ack, &ack[0]);
    CHECK(sc_read(s, OCW_MSG_PIN, &p) && ocw_decode_pin(&p, &pn) == OCW_OK && pn.channel_id == 1 && pn.message_id == 200 && pn.op == OCW_PIN_ADD);
    CHECK(sc_count(s, OCW_MSG_PIN) == 0 && oca_client_outbox_pending(s->cl) == 0);
    sc_stop(s);
}

/* Typing: the client says it is typing, in the channel or in a thread
 * (REQ-121); erik's, fanned out, shows where he types and nowhere else, and
 * never the reader herself. */
static void test_typing_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    oca_client_typing(s->cl, 1, 4242);
    sc_step(s);
    ocw_rbuf p; ocw_typing ty;
    CHECK(sc_read(s, OCW_MSG_TYPING, &p) && ocw_decode_typing(&p, &ty) == OCW_OK);
    CHECK(ty.channel_id == 1 && ty.thread_root == 4242);
    const oca_model *m = sc_model(s);
    uint64_t typers[4];
    ocw_typing_update tu = { 1, ERIK, 0 };
    FEED_STEP(s, ocw_encode_typing_update, &tu);
    CHECK(oca_model_typing(m, 1, 0, m->user_id, typers, 4) == 1 && typers[0] == ERIK);
    /* In a thread (REQ-121): shown there, and no longer in the main scroll. */
    tu.thread_root = 4242;
    FEED_STEP(s, ocw_encode_typing_update, &tu);
    CHECK(oca_model_typing(m, 1, 4242, m->user_id, typers, 4) == 1 && typers[0] == ERIK);
    CHECK(oca_model_typing(m, 1, 0, m->user_id, typers + 1, 3) == 0);
    sc_stop(s);
}

/* Reactions: the client asks to add one and to take it away; the count the
 * daemon fans out is what the model shows, and whether it is the reader's own. */
static void test_reaction_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_feed_msg(s, 100, 1, DANA, "hello from the core");
    sc_step(s);
    sc_drop(s);
    const oca_model *m = sc_model(s);
    oca_client_react(s->cl, 1, 100, ":+1:", 1);
    sc_step(s);
    ocw_rbuf p; ocw_react r;
    CHECK(sc_read(s, OCW_MSG_REACT, &p) && ocw_decode_react(&p, &r) == OCW_OK);
    CHECK(r.channel_id == 1 && r.message_id == 100 && r.op == 1 &&
          r.emoji.len == 4 && memcmp(r.emoji.ptr, ":+1:", 4) == 0);
    ocw_reaction_updated ru = { 100, 1, DANA, ocw_slice_str(":+1:"), 1, 1 };
    FEED_STEP(s, ocw_encode_reaction_updated, &ru);
    int mine = 0;
    CHECK(reaction_count(m, 1, 100, ":+1:", &mine) == 1 && mine == 1);
    /* erik's on top: two, one of them mine. */
    ocw_reaction_updated re = { 100, 1, ERIK, ocw_slice_str(":+1:"), 1, 2 };
    FEED_STEP(s, ocw_encode_reaction_updated, &re);
    CHECK(reaction_count(m, 1, 100, ":+1:", &mine) == 2 && mine == 1);
    oca_client_react(s->cl, 1, 100, ":+1:", 0);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_REACT, &p) && ocw_decode_react(&p, &r) == OCW_OK && r.op == 0);
    ocw_reaction_updated off = { 100, 1, DANA, ocw_slice_str(":+1:"), 0, 1 };
    FEED_STEP(s, ocw_encode_reaction_updated, &off);
    CHECK(reaction_count(m, 1, 100, ":+1:", &mine) == 1 && mine == 0);
    sc_stop(s);
}

/* Read receipts (REQ-090 seen-by): marking a channel read writes the read
 * cursor; erik's advanced cursor, fanned out, names him as having read up to
 * the message. */
static void test_seen_by_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_feed_msg(s, 100, 1, DANA, "hello from the core");
    sc_feed_msg(s, 101, 1, ERIK, "a reply");
    sc_step(s);
    sc_drop(s);
    const oca_model *m = sc_model(s);
    CHECK(channel_unread(m, 1) == 1);
    oca_client_mark_read(s->cl, 1);
    sc_step(s);
    CHECK(channel_unread(m, 1) == 0);
    ocw_rbuf p; ocw_client_ack ca;
    CHECK(sc_read(s, OCW_MSG_CLIENT_ACK, &p) && ocw_decode_client_ack(&p, &ca) == OCW_OK);
    CHECK(ca.channel_id == 1 && ca.message_id == 101);
    ocw_read_cursor cur = { 1, ERIK, 100 };
    FEED_STEP(s, ocw_encode_read_cursor, &cur);
    uint64_t seen[8];
    CHECK(oca_model_seen_by(m, 1, 100, m->user_id, seen, 8) == 1 && seen[0] == ERIK);
    sc_stop(s);
}

/* Catch-up in ONE frame (REQ-238): MARK_ALL_READ, the reader's unread gone
 * on the call, not on the reply; the seen-by that follows names the reader on
 * the newest message. */
static void test_mark_all_read_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_feed_msg(s, 101, 1, ERIK, "unread for dana");
    sc_feed_msg(s, 102, 1, DANA, "catch up on this");
    sc_step(s);
    sc_drop(s);
    const oca_model *m = sc_model(s);
    CHECK(channel_unread(m, 1) == 1);
    oca_client_mark_all_read(s->cl);
    CHECK(channel_unread(m, 1) == 0);
    sc_step(s);
    ocw_rbuf p;
    CHECK(sc_read(s, OCW_MSG_MARK_ALL_READ, &p));
    ocw_read_cursor cur = { 1, ERIK, 102 };
    FEED_STEP(s, ocw_encode_read_cursor, &cur);
    uint64_t seen[8];
    CHECK(oca_model_seen_by(m, 1, 102, m->user_id, seen, 8) == 1 && seen[0] == ERIK);
    sc_stop(s);
}

/* Whether a wire string says `str`. */
static int slice_is(ocw_slice s, const char *str) {
    return s.len == strlen(str) && (s.len == 0 || memcmp(s.ptr, str, s.len) == 0);
}

/* My own row in the roster, or NULL. */
static const oca_member *me_in_roster(const oca_model *m) {
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == m->user_id) return &m->users[i];
    return NULL;
}

/* A whole profile, as PROFILE_INFO carries it to each of its person's devices. */
static void sc_feed_profile(stc *s, uint64_t uid, const char *full, const char *title, const char *pronouns,
                            const char *phone, const char *tz, const char *voice) {
    static ocw_profile_info pi;
    memset(&pi, 0, sizeof pi);
    pi.user_id = uid;
    pi.display_name = ocw_slice_str(sc_name(uid));
    pi.email = pi.status_emoji = pi.status_text = pi.ooo_message = ocw_slice_str("");
    pi.full_name = ocw_slice_str(full); pi.title = ocw_slice_str(title); pi.pronouns = ocw_slice_str(pronouns);
    pi.phone = ocw_slice_str(phone); pi.timezone = ocw_slice_str(tz); pi.voice_id = ocw_slice_str(voice);
    FEED(s, ocw_encode_profile_info, &pi);
}

/* A person's second device (REQ-235, REQ-240, REQ-292): a profile saved
 * goes out whole, and what the daemon fans to every device of theirs is what
 * the roster shows; setting only the voice fetches the whole profile first
 * and sends it back with the voice, so every other field -- the phone saved
 * elsewhere among them -- is kept; a fold is asked for and shown as the
 * daemon says; and marking unread moves the badge at once, here and, by the
 * cursor the daemon repeats, there. */
static void test_second_device_frames(void) {
    stc *s = sc_start_as(ERIK, OCW_ROLE_MEMBER, NULL, NULL);
    if (!s) return;
    sc_feed_msg(s, 100, 1, DANA, "hello from the core");
    sc_step(s);
    oca_client_mark_read(s->cl, 1);
    sc_step(s);
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p;

    oca_client_set_profile(s->cl, T_FULLNAME, "Engineer", "he/him", "", "Europe/Oslo", "", "");
    sc_step(s);
    ocw_set_profile sp;
    CHECK(sc_read(s, OCW_MSG_SET_PROFILE, &p) && ocw_decode_set_profile(&p, &sp) == OCW_OK);
    CHECK(slice_is(sp.full_name, T_FULLNAME) && slice_is(sp.title, "Engineer") && slice_is(sp.pronouns, "he/him") &&
          slice_is(sp.timezone, "Europe/Oslo") && slice_is(sp.voice_id, ""));
    sc_feed_profile(s, ERIK, T_FULLNAME, "Engineer", "he/him", "", "Europe/Oslo", "");
    sc_step(s);
    const oca_member *me = me_in_roster(m);
    CHECK(me && !strcmp(me->full_name, T_FULLNAME) && !strcmp(me->title, "Engineer") &&
          !strcmp(me->pronouns, "he/him") && !strcmp(me->timezone, "Europe/Oslo"));
    /* The phone, saved from the other device. */
    sc_feed_profile(s, ERIK, T_FULLNAME, "Engineer", "he/him", "+47 555 01 99", "Europe/Oslo", "");
    sc_step(s);
    me = me_in_roster(m);
    CHECK(me && !strcmp(me->phone, "+47 555 01 99"));

    /* The voice alone: my whole profile asked for, and sent back with it. */
    oca_client_set_voice(s->cl, "test-voice-f");
    sc_step(s);
    ocw_get_profile gp;
    CHECK(sc_read(s, OCW_MSG_GET_PROFILE, &p) && ocw_decode_get_profile(&p, &gp) == OCW_OK && gp.user_id == 0);
    CHECK(sc_count(s, OCW_MSG_SET_PROFILE) == 0);
    sc_feed_profile(s, ERIK, T_FULLNAME, "Engineer", "he/him", "+47 555 01 99", "Europe/Oslo", "");
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SET_PROFILE, &p) && ocw_decode_set_profile(&p, &sp) == OCW_OK);
    CHECK(slice_is(sp.voice_id, "test-voice-f") && slice_is(sp.phone, "+47 555 01 99") &&
          slice_is(sp.title, "Engineer") && slice_is(sp.timezone, "Europe/Oslo") &&
          slice_is(sp.full_name, T_FULLNAME) && slice_is(sp.pronouns, "he/him"));
    sc_feed_profile(s, ERIK, T_FULLNAME, "Engineer", "he/him", "+47 555 01 99", "Europe/Oslo", "test-voice-f");
    sc_step(s);
    me = me_in_roster(m);
    CHECK(me && !strcmp(me->voice_id, "test-voice-f") && !strcmp(me->phone, "+47 555 01 99") &&
          !strcmp(me->title, "Engineer") && !strcmp(me->timezone, "Europe/Oslo"));

    /* A message folded away on one device is folded here, and opened again. */
    oca_client_set_collapsed(s->cl, 100, 1);
    sc_step(s);
    ocw_set_collapsed sc;
    CHECK(sc_read(s, OCW_MSG_SET_COLLAPSED, &p) && ocw_decode_set_collapsed(&p, &sc) == OCW_OK &&
          sc.message_id == 100 && sc.on == 1);
    ocw_set_collapsed fold = { 100, 1 };
    FEED_STEP(s, ocw_encode_collapsed_updated, &fold);
    CHECK(find_msg(m, 1, 100) && find_msg(m, 1, 100)->collapsed);
    fold.on = 0;
    FEED_STEP(s, ocw_encode_collapsed_updated, &fold);
    CHECK(find_msg(m, 1, 100) && !find_msg(m, 1, 100)->collapsed);

    /* Marked unread: at once here; and from the other device, by the cursor
     * the daemon repeats for this person. */
    CHECK(channel_unread(m, 1) == 0);
    oca_client_set_read_cursor(s->cl, 1, 0);
    CHECK(channel_unread(m, 1) > 0);
    sc_step(s);
    ocw_set_read_cursor rc;
    CHECK(sc_read(s, OCW_MSG_SET_READ_CURSOR, &p) && ocw_decode_set_read_cursor(&p, &rc) == OCW_OK &&
          rc.channel_id == 1 && rc.message_id == 0);
    oca_client_mark_read(s->cl, 1);
    sc_step(s);
    CHECK(channel_unread(m, 1) == 0);
    ocw_read_cursor back = { 1, ERIK, 0 };
    FEED_STEP(s, ocw_encode_read_cursor, &back);
    CHECK(channel_unread(m, 1) > 0);
    sc_stop(s);
}

/* A channel's description (REQ-034) is not on the channel list, so it is
 * UNKNOWN until asked for -- which is what description_known says, since a
 * NULL cannot tell "none" from "never fetched". Asking fills it; one set by
 * someone else, fanned out, replaces it; setting it is UPDATE_CHANNEL. */
static void test_description_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    oca_channel *ch = oca_model_channel((oca_model *)m, 1);
    CHECK(ch && !ch->description_known);
    oca_client_get_channel_description(s->cl, 1);
    sc_step(s);
    ocw_rbuf p; ocw_get_channel_description gd;
    CHECK(sc_read(s, OCW_MSG_GET_CHANNEL_DESCRIPTION, &p) && ocw_decode_get_channel_description(&p, &gd) == OCW_OK &&
          gd.channel_id == 1);
    ocw_channel_description cd = { 1, ocw_slice_str("") };
    FEED_STEP(s, ocw_encode_channel_description, &cd);
    ch = oca_model_channel((oca_model *)m, 1);
    CHECK(ch && ch->description_known && ch->description == NULL);
    oca_client_update_channel(s->cl, 1, OCW_CHUP_DESCRIPTION, T_DESCR);
    sc_step(s);
    ocw_update_channel uc;
    CHECK(sc_read(s, OCW_MSG_UPDATE_CHANNEL, &p) && ocw_decode_update_channel(&p, &uc) == OCW_OK &&
          uc.channel_id == 1 && uc.op == OCW_CHUP_DESCRIPTION && slice_is(uc.value, T_DESCR));
    cd.description = ocw_slice_str(T_DESCR);
    FEED_STEP(s, ocw_encode_channel_description, &cd);
    ch = oca_model_channel((oca_model *)m, 1);
    CHECK(ch && ch->description && strcmp(ch->description, T_DESCR) == 0);
    sc_stop(s);
}

/* What this daemon offers (CAPABILITIES), by name. */
static void sc_feed_caps(stc *s, const char *const *names, uint8_t n) {
    ocw_capabilities caps;
    memset(&caps, 0, sizeof caps);
    caps.count = n;
    for (uint8_t i = 0; i < n; i++) caps.names[i] = ocw_slice_str(names[i]);
    FEED(s, ocw_encode_capabilities, &caps);
}

/* A summary as the daemon stores it: an overview citing message 100, its
 * poster, the count and the source it cites. */
#define CSUM_BODY "{\"summary\":{\"overview\":{\"text\":\"" CSUM_OVERVIEW "\",\"refs\":[100]},\"topics\":[]}," \
                  "\"posters\":[{\"id\":2,\"name\":\"dana\"}],\"count\":1," \
                  "\"sources\":{\"100\":{\"author\":\"dana\",\"author_id\":2,\"at\":1100,\"parent\":0,\"text\":\"x\"}}}"

/* The SUMMARIZE the client wrote for `req`, read back. */
static int sc_summarize_read(stc *s, uint32_t req, uint8_t scope) {
    ocw_rbuf p; ocw_summarize sz;
    return sc_read(s, OCW_MSG_SUMMARIZE, &p) && ocw_decode_summarize(&p, &sz) == OCW_OK &&
           sz.req_id == req && sz.channel_id == 1 && sz.scope == scope;
}

static void sc_feed_summary(stc *s, uint32_t req, uint8_t status) {
    ocw_summary sm = { req, status, 9, 1, 1000, 2000, ocw_slice_str("stub"),
                       ocw_slice_str(status == OCW_SUM_OK ? CSUM_BODY : "") };
    FEED_STEP(s, ocw_encode_summary, &sm);
}

/* A summary (REQ-310): offered because the daemon summarizes; asked for,
 * it opens loading and fills with what the daemon sends; asked again it is a
 * new request; closed, it is gone. One closed while it is made is detached,
 * and its person is told when it is (SUMMARY_READY), which opens as it was
 * made; one cancelled is cancelled, and nothing it said after counts. */
/* A text file's summary (OCW_SUM_FILE): the request names the file; the pane
 * keeps its name; asking again names it again. */
static void test_summary_file_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    uint32_t req = oca_client_summarize_file(s->cl, 1, 0x6001, "quote.txt");
    CHECK(req != 0 && m->summary_open && m->summary_scope == OCW_SUM_FILE && m->summary_attachment == 0x6001 &&
          !strcmp(m->summary_file_name, "quote.txt"));
    sc_step(s);
    ocw_rbuf p; ocw_summarize sm;
    CHECK(sc_read(s, OCW_MSG_SUMMARIZE, &p) && ocw_decode_summarize(&p, &sm) == OCW_OK && sm.req_id == req &&
          sm.scope == OCW_SUM_FILE && sm.attachment_id == 0x6001 && sm.channel_id == 1);
    CHECK(oca_client_summarize_file(s->cl, 1, 0, "none") == 0);   /* no file, no request */
    sc_stop(s);
}

/* A thread's summary (OCW_SUM_THREAD): the request names the thread, and asking
 * again after a failure names it again. */
static void test_summary_thread_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    uint32_t req = oca_client_summarize_thread(s->cl, 1, 900);
    for (int again = 0; again < 2; again++) {
        CHECK(req != 0 && m->summary_open && m->summary_scope == OCW_SUM_THREAD && m->summary_root == 900);
        sc_step(s);
        ocw_rbuf p; ocw_summarize sm;
        CHECK(sc_read(s, OCW_MSG_SUMMARIZE, &p) && ocw_decode_summarize(&p, &sm) == OCW_OK && sm.req_id == req &&
              sm.scope == OCW_SUM_THREAD && sm.thread_root == 900 && sm.attachment_id == 0 && sm.channel_id == 1);
        if (again) break;
        sc_feed_summary(s, req, OCW_SUM_FAILED);
        CHECK(!m->summary_loading && m->summary_status == OCW_SUM_FAILED);
        sc_drop(s);
        uint32_t first = req;
        req = oca_client_summary_retry(s->cl);
        CHECK(req != first);
    }
    CHECK(oca_client_summarize_thread(s->cl, 1, 0) == 0);   /* no thread, no request */
    sc_stop(s);
}

static void test_summary_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    const oca_model *m = sc_model(s);
    CHECK(!oca_model_summarize_available(m));
    static const char *const caps[] = { OCW_CAP_SUMMARIZE };
    sc_feed_caps(s, caps, 1);
    sc_step(s);
    CHECK(oca_model_summarize_available(m));
    sc_drop(s);

    uint32_t req = oca_client_summarize(s->cl, 1, OCW_SUM_WEEK, 0, 0);
    CHECK(req != 0);
    CHECK(m->summary_open && m->summary_channel == 1 && m->summary_loading);
    sc_step(s);
    CHECK(sc_summarize_read(s, req, OCW_SUM_WEEK));
    sc_feed_summary(s, req, OCW_SUM_OK);
    CHECK(m->summary_open && !m->summary_loading);
    /* A span of one short message: its overview, citing it. */
    CHECK(m->summary_status == OCW_SUM_OK && !strcmp(m->summary.overview, CSUM_OVERVIEW) &&
          m->summary.n_refs >= 1 && m->summary.n_posters >= 1 &&
          m->summary.count >= 1 && m->summary.n_sources >= 1 &&
          m->summary_end > m->summary_start);
    uint32_t again = oca_client_summarize(s->cl, 1, OCW_SUM_WEEK, 0, 0);
    CHECK(again != req);
    sc_step(s);
    CHECK(sc_summarize_read(s, again, OCW_SUM_WEEK));
    /* An answer to the request it replaced is not this one's. */
    sc_feed_summary(s, req, OCW_SUM_FAILED);
    CHECK(m->summary_loading);
    sc_feed_summary(s, again, OCW_SUM_OK);
    CHECK(m->summary_open && !m->summary_loading && m->summary_status == OCW_SUM_OK);
    /* Nothing to retry in a summary that was made. */
    CHECK(oca_client_summary_retry(s->cl) == 0);
    oca_client_close_summary(s->cl);
    CHECK(!m->summary_open && m->summary.n_topics == 0);
    /* Today, the newest span, is asked for and made. */
    uint32_t today = oca_client_summarize(s->cl, 1, OCW_SUM_TODAY, 0, 0);
    CHECK(today != 0);
    CHECK(m->summary_open && m->summary_scope == OCW_SUM_TODAY);
    sc_step(s);
    CHECK(sc_summarize_read(s, today, OCW_SUM_TODAY));
    sc_feed_summary(s, today, OCW_SUM_OK);
    CHECK(m->summary_open && !m->summary_loading && m->summary_status == OCW_SUM_OK);
    oca_client_close_summary(s->cl);
    /* A span past the newest is not one. */
    CHECK(oca_client_summarize(s->cl, 1, OCW_SUM_TODAY + 1, 0, 0) == 0 && !m->summary_open);
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_SUMMARIZE) == 0);

    /* Closed while it is made: detached, and its person told when it is. */
    uint64_t now_ms = 5u * 86400000ull;
    uint32_t r3 = oca_client_summarize(s->cl, 1, OCW_SUM_RANGE, now_ms - 3 * 86400000ull, now_ms + 86400000ull);
    CHECK(r3 != 0);
    sc_step(s);
    CHECK(sc_summarize_read(s, r3, OCW_SUM_RANGE));
    ocw_summary_queued q = { r3, 1 };
    FEED_STEP(s, ocw_encode_summary_queued, &q);
    oca_client_close_summary(s->cl);         /* still being made: detached */
    CHECK(!m->summary_open);
    sc_step(s);
    ocw_rbuf p; ocw_summary_req sr;
    CHECK(sc_read(s, OCW_MSG_SUMMARY_DETACH, &p) && ocw_decode_summary_req(&p, &sr) == OCW_OK && sr.req_id == r3);
    ocw_summary_ready rd = { 77, 1, OCW_SUM_RANGE, OCW_SUM_OK, now_ms - 3 * 86400000ull, now_ms + 86400000ull, now_ms };
    FEED_STEP(s, ocw_encode_summary_ready, &rd);
    CHECK(m->n_sum_notices == 1);
    oca_summary_notice n;
    CHECK(oca_model_summary_notice_take((oca_model *)m, &n) == 1 && n.status == OCW_SUM_OK && n.channel_id == 1 &&
          n.scope == OCW_SUM_RANGE);
    uint32_t ro = oca_client_summary_open_notice(s->cl, n.id, 0, 0);
    CHECK(ro != 0);
    CHECK(m->summary_open && m->summary_loading && m->n_sum_notices == 0);
    sc_step(s);
    ocw_summary_open so;
    CHECK(sc_read(s, OCW_MSG_SUMMARY_OPEN, &p) && ocw_decode_summary_open(&p, &so) == OCW_OK &&
          so.req_id == ro && so.notice_id == 77);
    sc_feed_summary(s, ro, OCW_SUM_OK);
    CHECK(m->summary_open && !m->summary_loading);
    CHECK(m->summary_status == OCW_SUM_OK && !strcmp(m->summary.overview, CSUM_OVERVIEW));
    oca_client_close_summary(s->cl);

    /* Cancelled while it is made: closed here, and nothing told after. */
    uint32_t r4 = oca_client_summarize(s->cl, 1, OCW_SUM_RANGE, now_ms - 4 * 86400000ull, now_ms + 86400000ull);
    sc_step(s);
    CHECK(sc_summarize_read(s, r4, OCW_SUM_RANGE));
    oca_client_summary_cancel(s->cl);
    CHECK(!m->summary_open);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SUMMARY_CANCEL, &p) && ocw_decode_summary_req(&p, &sr) == OCW_OK && sr.req_id == r4);
    sc_feed_summary(s, r4, OCW_SUM_CANCELLED);
    CHECK(!m->summary_open && m->n_sum_notices == 0);
    /* A summary asked after it is made. */
    uint32_t r5 = oca_client_summarize(s->cl, 1, OCW_SUM_RANGE, now_ms - 5 * 86400000ull, now_ms + 86400000ull);
    sc_step(s);
    CHECK(sc_summarize_read(s, r5, OCW_SUM_RANGE));
    sc_feed_summary(s, r5, OCW_SUM_OK);
    CHECK(m->summary_open && !m->summary_loading && m->summary_status == OCW_SUM_OK);
    CHECK(m->n_sum_notices == 0);
    oca_client_close_summary(s->cl);
    sc_stop(s);
}

/* Who reacted (REQ-071): asked for one message, the list the daemon sends
 * pairs each reactor with the emoji they used; closing it empties it. */
static void test_who_reacted_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_feed_msg(s, 100, 1, DANA, "hello from the core");
    sc_step(s);
    sc_drop(s);
    const oca_model *m = sc_model(s);
    oca_client_list_reactions(s->cl, 1, 100);
    sc_step(s);
    ocw_rbuf p; ocw_list_reactions lr;
    CHECK(sc_read(s, OCW_MSG_LIST_REACTIONS, &p) && ocw_decode_list_reactions(&p, &lr) == OCW_OK &&
          lr.channel_id == 1 && lr.message_id == 100);
    ocw_reaction_entry re[2] = { { ocw_slice_str(":+1:"), ERIK }, { ocw_slice_str(":tada:"), DANA } };
    ocw_reactions rs = { 100, 2, re };
    FEED_STEP(s, ocw_encode_reactions, &rs);
    CHECK(m->reactlist_open && m->n_reactors >= 2);
    int erik_thumb = 0, dana_tada = 0;
    for (size_t j = 0; j < m->n_reactors; j++) {
        const char *nm = oca_model_user_name(m, m->reactors[j].user_id);
        if (nm && strcmp(nm, "erik") == 0 && strcmp(m->reactors[j].emoji, ":+1:") == 0) erik_thumb = 1;
        if (nm && strcmp(nm, "dana") == 0 && strcmp(m->reactors[j].emoji, ":tada:") == 0) dana_tada = 1;
    }
    CHECK(erik_thumb && dana_tada);
    oca_client_close_reactions(s->cl);
    CHECK(!m->reactlist_open && m->n_reactors == 0);
    sc_stop(s);
}

/* A poll's state as the daemon sends it after its message: three colours,
 * the counts, how many voted and the reader's own picks. */
static void sc_feed_poll(stc *s, uint64_t mid, uint32_t blue, int has_mine, uint16_t mine) {
    ocw_poll_msg pm;
    memset(&pm, 0, sizeof pm);
    pm.message_id = mid; pm.channel_id = 1; pm.voters = blue; pm.mine = mine; pm.n_options = 3;
    pm.flags = has_mine ? OCW_POLL_HAS_MINE : 0;   /* the voter's own copy says what they picked */
    pm.options[0].label = ocw_slice_str("red");
    pm.options[1].label = ocw_slice_str("green");
    pm.options[2].label = ocw_slice_str("blue");
    pm.options[2].count = blue;
    FEED(s, ocw_encode_poll, &pm);
}

/* Polls (REQ-225): offered by the daemon; posting one writes its question
 * and options (one option is refused here, before anything is sent); the poll
 * that comes back is shown with its options; a vote writes the picks; the
 * counts are the daemon's, the reader's choice hers alone -- another's vote, sent
 * without it, keeps it; who voted is asked
 * for and named. */
static void test_poll_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    const oca_model *m = sc_model(s);
    static const char *const caps[] = { OCW_CAP_POLLS };
    sc_feed_caps(s, caps, 1);
    sc_step(s);
    CHECK(oca_model_has_capability(m, OCW_CAP_POLLS));
    sc_drop(s);
    const char *colours[3] = { "red", "green", "blue" };
    CHECK(oca_client_post_poll(s->cl, 1, 0, T_POLL, colours, 3, 0, 0) == 0);
    CHECK(oca_client_post_poll(s->cl, 1, 0, T_POLL, colours, 1, 0, 0) == -1);   /* one option: refused here */
    sc_step(s);
    ocw_rbuf p; ocw_post_poll pp;
    CHECK(sc_read(s, OCW_MSG_POST_POLL, &p) && ocw_decode_post_poll(&p, &pp) == OCW_OK);
    CHECK(pp.channel_id == 1 && slice_is(pp.question, T_POLL) && pp.n_options == 3 && slice_is(pp.options[2], "blue"));
    CHECK(sc_count(s, OCW_MSG_POST_POLL) == 0);
    sc_feed_msg(s, 200, 1, DANA, T_POLL);
    sc_feed_poll(s, 200, 0, 1, 0);
    sc_step(s);
    const oca_msg *pm = channel_msg_by_body(m, 1, T_POLL);
    CHECK(pm && pm->poll && pm->poll->n_options == 3 && pm->poll->voters == 0);
    uint8_t blue[1] = { 2 };
    oca_client_vote(s->cl, 1, 200, blue, 1);
    sc_step(s);
    ocw_vote v;
    CHECK(sc_read(s, OCW_MSG_VOTE, &p) && ocw_decode_vote(&p, &v) == OCW_OK &&
          v.message_id == 200 && v.count == 1 && v.picks[0] == 2);
    sc_feed_poll(s, 200, 1, 1, 0x4);
    sc_step(s);
    CHECK(oca_model_poll(m, 1, 200) && oca_model_poll(m, 1, 200)->mine == 0x4 &&
          oca_model_poll(m, 1, 200)->counts[2] == 1);
    /* Someone else's vote moves the count, not the reader's choice. */
    sc_feed_poll(s, 200, 2, 0, 0);
    sc_step(s);
    CHECK(oca_model_poll(m, 1, 200)->counts[2] == 2 && oca_model_poll(m, 1, 200)->mine == 0x4);
    oca_client_list_poll_voters(s->cl, 1, 200);
    sc_step(s);
    ocw_list_poll_voters lv;
    CHECK(sc_read(s, OCW_MSG_LIST_POLL_VOTERS, &p) && ocw_decode_list_poll_voters(&p, &lv) == OCW_OK &&
          lv.message_id == 200);
    ocw_poll_voter vs[1] = { { 2, ERIK } };
    ocw_wbuf w; ocw_wbuf_init(&w, g_feed, sizeof g_feed);
    sc_feed_frame(s, ocw_encode_poll_voters(&w, OCW_PROTOCOL_VERSION, 200, vs, 1) == OCW_OK ? w.len : 0);
    sc_step(s);
    CHECK(m->voterlist_open && m->n_voters == 1);
    const char *who = m->n_voters ? oca_model_user_name(m, m->voters[0].user_id) : NULL;
    CHECK(who && strcmp(who, "erik") == 0 && m->voters[0].option == 2);
    oca_client_close_poll_voters(s->cl);
    sc_stop(s);
}

/* The notification preferences as NOTIFY_PREFS syncs them: channel 1 at `level`. */
static void sc_feed_notify(stc *s, uint8_t level) {
    ocw_notify_pref_entry ne = { 1, level, 0, 0, 0 };
    ocw_notify_prefs np = { OCW_NOTIFY_ALL, 1, &ne };
    FEED_STEP(s, ocw_encode_notify_prefs, &np);
}

/* Notification preferences (REQ-130-136): a channel's level, the
 * schedule (a per-weekday one, so what comes back proves the rows and not
 * merely the base window, returned in weekday order), opening the overlay
 * asks again, turning the schedule off keeps no days behind, and keywords and
 * priority people -- with the client's own matcher agreeing with the list. */
static void test_notify_prefs_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p;
    oca_client_set_notify_pref(s->cl, 1, OCW_NOTIFY_MENTIONS);
    sc_step(s);
    ocw_set_notify_pref snp;
    CHECK(sc_read(s, OCW_MSG_SET_NOTIFY_PREF, &p) && ocw_decode_set_notify_pref(&p, &snp) == OCW_OK &&
          snp.channel_id == 1 && snp.level == OCW_NOTIFY_MENTIONS);
    sc_feed_notify(s, OCW_NOTIFY_MENTIONS);
    CHECK(oca_model_channel((oca_model *)m, 1) &&
          oca_model_channel((oca_model *)m, 1)->notify_level == OCW_NOTIFY_MENTIONS);

    {   /* Mon 9-5, Sun off; the window is the ALLOWED range, 07:00 to 22:00. */
        ocw_schedule_day d[2] = { { 1, 1, 540, 1020 }, { 0, 0, 0, 0 } };
        oca_client_set_schedule(s->cl, OCW_DND_CUSTOM, -300, 420, 1320, d, 2);
    }
    sc_step(s);
    ocw_schedule sch; ocw_schedule_day days[OCW_SCHEDULE_DAYS];
    CHECK(sc_read(s, OCW_MSG_SET_SCHEDULE, &p) && ocw_decode_schedule(&p, &sch, days) == OCW_OK);
    CHECK(sch.mode == OCW_DND_CUSTOM && sch.tz_offset_min == -300 && sch.start_min == 420 && sch.end_min == 1320 &&
          sch.count == 2);
    {   /* Stored, and returned, in weekday order. */
        ocw_schedule_day back[2] = { { 0, 0, 0, 0 }, { 1, 1, 540, 1020 } };
        ocw_schedule sb = { OCW_DND_CUSTOM, -300, 420, 1320, 2, back };
        FEED_STEP(s, ocw_encode_schedule, &sb);
    }
    CHECK(m->dnd_mode == OCW_DND_CUSTOM && m->allow_start_min == 420 && m->allow_end_min == 1320 &&
          m->n_sched_days == 2 && m->tz_offset_min == -300);
    CHECK(m->sched_days[0].weekday == 0 && m->sched_days[0].enabled == 0);
    CHECK(m->sched_days[1].weekday == 1 && m->sched_days[1].start_min == 540);
    /* Opening the prefs overlay re-syncs and the channel level survives. */
    oca_client_toggle_prefs(s->cl, 1);
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_LIST_NOTIFY_PREFS) == 1);
    sc_feed_notify(s, OCW_NOTIFY_MENTIONS);
    CHECK(m->prefs_open && oca_model_channel((oca_model *)m, 1)->notify_level == OCW_NOTIFY_MENTIONS);
    /* Turning the schedule off keeps nothing behind. */
    oca_client_set_schedule(s->cl, OCW_DND_OFF, -300, 0, 0, NULL, 0);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SET_SCHEDULE, &p) && ocw_decode_schedule(&p, &sch, days) == OCW_OK &&
          sch.mode == OCW_DND_OFF && sch.count == 0);
    {
        ocw_schedule off = { OCW_DND_OFF, -300, 0, 0, 0, NULL };
        FEED_STEP(s, ocw_encode_schedule, &off);
    }
    CHECK(m->dnd_mode == OCW_DND_OFF && m->n_sched_days == 0);

    /* Keywords and priority people (REQ-135). */
    {
        char terms[2][OCW_KEYWORD_MAX] = { "deploy", "release train" };
        oca_client_set_keywords(s->cl, terms, 2);
    }
    sc_step(s);
    ocw_slice kw[8]; uint8_t nkw = 0;
    CHECK(sc_read(s, OCW_MSG_SET_KEYWORDS, &p) && ocw_decode_set_keywords(&p, kw, 8, &nkw) == OCW_OK &&
          nkw == 2 && slice_is(kw[1], "release train"));
    ocw_slice ks[2] = { ocw_slice_str("deploy"), ocw_slice_str("release train") };
    ocw_alert_prefs ap = { 2, ks, 0, NULL };
    FEED_STEP(s, ocw_encode_alert_prefs, &ap);
    CHECK(m->n_kw_terms == 2);
    CHECK(oca_model_keyword_hit(m, "ship the deploy now", 19, NULL, NULL));
    CHECK(oca_model_keyword_hit(m, "the release train leaves", 24, NULL, NULL));
    /* "deploy" must not match "deployment". */
    CHECK(!oca_model_keyword_hit(m, "the deployment is fine", 22, NULL, NULL));
    uint64_t vip_id = oca_model_user_id(m, "erik");
    CHECK(vip_id != 0);
    { uint64_t vip[1] = { vip_id }; oca_client_set_priority(s->cl, vip, 1); }
    sc_step(s);
    uint64_t people[8]; uint8_t np = 0;
    CHECK(sc_read(s, OCW_MSG_SET_PRIORITY, &p) && ocw_decode_set_priority(&p, people, 8, &np) == OCW_OK &&
          np == 1 && people[0] == vip_id);
    ap.n_people = 1; ap.people = &vip_id;
    FEED_STEP(s, ocw_encode_alert_prefs, &ap);
    CHECK(m->n_pri_people == 1 && oca_model_is_priority(m, vip_id));
    CHECK(!oca_model_is_priority(m, 999999));
    oca_client_toggle_prefs(s->cl, 0);
    CHECK(!m->prefs_open);
    sc_stop(s);
}

/* The synced-settings bucket of this frontend ("tui"), as CLIENT_SETTINGS
 * snapshots it after every change and on every device of its person. */
static void sc_feed_settings(stc *s, const char *bucket, const ocw_client_setting_entry *e, uint16_t n) {
    ocw_client_settings cs = { ocw_slice_str(bucket), n, e };
    FEED_STEP(s, ocw_encode_client_settings, &cs);
}

/* Synced client settings: subscribing asks for the bucket; a key set is
 * written for this frontend's bucket; each snapshot replaces the model's, a
 * key with an empty value deleted; a snapshot of another frontend's bucket is
 * not this one's. */
static void test_settings_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p;
    oca_client_list_settings(s->cl);
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_LIST_CLIENT_SETTINGS) == 1);
    sc_feed_settings(s, "tui", NULL, 0);
    CHECK(m->settings_synced);
    oca_client_set_setting(s->cl, "mouse", "1");
    sc_step(s);
    ocw_set_client_setting cs;
    CHECK(sc_read(s, OCW_MSG_SET_CLIENT_SETTING, &p) && ocw_decode_set_client_setting(&p, &cs) == OCW_OK &&
          slice_is(cs.client_type, "tui") && slice_is(cs.key, "mouse") && slice_is(cs.value, "1"));
    ocw_client_setting_entry e[2] = { { ocw_slice_str("mouse"), ocw_slice_str("1") },
                                      { ocw_slice_str("time_24h"), ocw_slice_str("1") } };
    sc_feed_settings(s, "tui", e, 1);
    CHECK(oca_model_setting(m, "mouse") && strcmp(oca_model_setting(m, "mouse"), "1") == 0);
    sc_feed_settings(s, "tui", e, 2);   /* a second key: both persist */
    CHECK(oca_model_setting(m, "time_24h") && strcmp(oca_model_setting(m, "time_24h"), "1") == 0 &&
          oca_model_setting(m, "mouse") != NULL);
    oca_client_set_setting(s->cl, "mouse", "");       /* empty value deletes the key */
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SET_CLIENT_SETTING, &p) && ocw_decode_set_client_setting(&p, &cs) == OCW_OK &&
          slice_is(cs.key, "mouse") && slice_is(cs.value, ""));
    sc_feed_settings(s, "tui", e + 1, 1);
    CHECK(oca_model_setting(m, "mouse") == NULL && oca_model_setting(m, "time_24h") != NULL);
    sc_feed_settings(s, "gui", e, 1);   /* another frontend's */
    CHECK(oca_model_setting(m, "mouse") == NULL && oca_model_setting(m, "time_24h") != NULL);
    sc_stop(s);
}

/* What a client with settings not stored yet last asked to have kept. */
static char g_kept[4096];
static void keep_text(const char *name, const char *text) {
    CHECK(strcmp(name, "ws.7") == 0);
    snprintf(g_kept, sizeof g_kept, "%s", text);
}

/* The one SET_CLIENT_SETTING written since the last drop is `key` with `value`. */
static int sc_sent_setting(stc *s, const char *key, const char *value) {
    ocw_rbuf p;
    ocw_set_client_setting cs;
    return sc_count(s, OCW_MSG_SET_CLIENT_SETTING) == 1 && sc_read(s, OCW_MSG_SET_CLIENT_SETTING, &p) &&
           ocw_decode_set_client_setting(&p, &cs) == OCW_OK && slice_is(cs.key, key) && slice_is(cs.value, value);
}

/* Settings changed and not stored yet: kept as they change and until a snapshot
 * shows them; a client ended before that has the next send them, unless what is
 * stored is no longer what they were changed from. */
static void test_settings_unsaved(void) {
    static const ocw_client_setting_entry WAS[] = { { { (const uint8_t *)"mouse", 5 }, { (const uint8_t *)"1", 1 } } };
    ocw_client_setting_entry both[2] = { { ocw_slice_str("mouse"), ocw_slice_str("0") }, { ocw_slice_str("prefs"), ocw_slice_str("M:1; \xC3\xA9") } };
    char first[4096];
    g_kept[0] = '\0';
    stc *s = sc_start();
    if (!s) return;
    oca_client_keep_unsaved(s->cl, "ws.7", NULL, keep_text);
    CHECK(oca_client_keeps_unsaved(s->cl) && !g_kept[0]);
    sc_feed_settings(s, "tui", WAS, 1);
    oca_client_set_setting(s->cl, "mouse", "1");                  /* as it is stored: nothing to keep */
    CHECK(!g_kept[0]);
    oca_client_set_setting(s->cl, "mouse", "0");
    snprintf(first, sizeof first, "%s", g_kept);
    CHECK(first[0]);                                              /* at once, not at the next turn */
    oca_client_set_setting(s->cl, "prefs", "M:2");
    oca_client_set_setting(s->cl, "prefs", "M:1; \xC3\xA9");       /* changed again: the last */
    CHECK(strlen(g_kept) > strlen(first));
    char two[4096];
    snprintf(two, sizeof two, "%s", g_kept);
    sc_stop(s);                                                   /* ended, none of it sent */
    CHECK(!strcmp(g_kept, two));

    /* The next client: sent once the settings are here, and shown as changed meanwhile. */
    s = sc_start();
    if (!s) return;
    oca_client_keep_unsaved(s->cl, "ws.7", two, keep_text);
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_SET_CLIENT_SETTING) == 0 && !strcmp(g_kept, two));
    sc_feed_settings(s, "tui", WAS, 1);
    const oca_model *m = sc_model(s);
    CHECK(!strcmp(oca_model_setting(m, "mouse"), "0") && !strcmp(oca_model_setting(m, "prefs"), "M:1; \xC3\xA9"));
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_SET_CLIENT_SETTING) == 2);
    sc_feed_settings(s, "tui", both, 1);                          /* the first stored, the second not yet */
    CHECK(!strcmp(oca_model_setting(m, "prefs"), "M:1; \xC3\xA9") && g_kept[0] && strcmp(g_kept, two) != 0);
    sc_feed_settings(s, "tui", both, 2);
    CHECK(!g_kept[0]);                                            /* both stored: nothing kept */
    sc_stop(s);

    /* Changed elsewhere since, or stored after all: not sent, and no longer kept. */
    for (int i = 0; i < 2; i++) {
        s = sc_start();
        if (!s) return;
        sc_drop(s);
        ocw_client_setting_entry now = { ocw_slice_str("mouse"), ocw_slice_str(i ? "0" : "2") };
        sc_feed_settings(s, "tui", &now, 1);                      /* here before what was kept is given */
        oca_client_keep_unsaved(s->cl, "ws.7", first, keep_text);
        sc_step(s);
        CHECK(sc_count(s, OCW_MSG_SET_CLIENT_SETTING) == 0 && !g_kept[0]);
        CHECK(!strcmp(oca_model_setting(sc_model(s), "mouse"), i ? "0" : "2"));
        sc_stop(s);
    }

    /* Changed twice and ended with only the first stored: the second is still sent. */
    s = sc_start();
    if (!s) return;
    oca_client_keep_unsaved(s->cl, "ws.7", NULL, keep_text);
    sc_feed_settings(s, "tui", WAS, 1);
    oca_client_set_setting(s->cl, "mouse", "0");
    oca_client_set_setting(s->cl, "mouse", "2");
    sc_feed_settings(s, "tui", both, 1);
    sc_stop(s);
    snprintf(two, sizeof two, "%s", g_kept);
    s = sc_start();
    if (!s) return;
    oca_client_keep_unsaved(s->cl, "ws.7", two, keep_text);
    sc_feed_settings(s, "tui", both, 1);
    sc_drop(s);
    sc_step(s);
    CHECK(sc_sent_setting(s, "mouse", "2"));
    sc_stop(s);

    /* Changed here before what was kept is given: this change, not that one. */
    s = sc_start();
    if (!s) return;
    sc_feed_settings(s, "tui", WAS, 1);
    sc_drop(s);
    oca_client_set_setting(s->cl, "mouse", "3");
    oca_client_keep_unsaved(s->cl, "ws.7", first, keep_text);
    sc_step(s);
    CHECK(sc_sent_setting(s, "mouse", "3"));
    sc_stop(s);

    /* A key taken away is sent as that, and is gone here too. Text that is not settings is nothing. */
    s = sc_start();
    if (!s) return;
    sc_feed_settings(s, "tui", WAS, 1);
    oca_client_keep_unsaved(s->cl, "ws.7", "6d6f757365 31 \n6d6f7 not", keep_text);
    CHECK(!oca_model_setting(sc_model(s), "mouse"));
    sc_drop(s);
    sc_step(s);
    CHECK(sc_sent_setting(s, "mouse", ""));
    sc_feed_settings(s, "tui", NULL, 0);
    CHECK(!g_kept[0]);
    sc_stop(s);
}

/* An error the daemon answers with. */
static void sc_feed_error(stc *s, uint16_t code) {
    ocw_error er = { code, 0, ocw_slice_str(""), ocw_slice_str("refused") };
    FEED(s, ocw_encode_error, &er);
}

/* An error that is not fatal is said as a notice; a fatal one ends the
 * connection, which says it, and raises no notice as well. */
static void test_fatal_error_no_notice(void) {
    stc *s = sc_start();
    if (!s) return;
    const oca_model *m = sc_model(s);
    sc_drop(s);
    uint32_t seq = m->error_seq;
    sc_feed_error(s, OCW_ERR_INTERNAL);
    sc_step(s);
    CHECK(m->error_seq != seq && m->last_error_kind == OCA_CERR_REFUSED && m->last_error_code == OCW_ERR_INTERNAL &&
          strcmp(m->last_error, ocw_error_text(OCW_ERR_INTERNAL)) == 0 && m->connected);
    seq = m->error_seq;
    ocw_error fatal = { OCW_ERR_INTERNAL, 1, ocw_slice_str(""), ocw_slice_str("injected") };
    FEED(s, ocw_encode_error, &fatal);
    sc_step(s);
    /* One error, the lost connection's: no refusal said before it. */
    CHECK(!m->connected && m->error_seq == seq + 1 && m->last_error_kind == OCA_CERR_RECONNECTING);
    sc_stop(s);
}

/* A channel as CHANNEL_INFO describes it, the ack for create, join and DM. */
static void sc_feed_info(stc *s, uint64_t id, const char *name, uint8_t kind, uint8_t joined, uint64_t peer) {
    static ocw_channel_info ci;
    memset(&ci, 0, sizeof ci);
    ci.channel_id = id; ci.kind = kind; ci.name = ocw_slice_str(name); ci.is_public = kind == OCW_CHANNEL_KIND;
    ci.joined = joined; ci.peer_id = peer; ci.topic = ocw_slice_str("");
    FEED(s, ocw_encode_channel_info, &ci);
}


/* The client's part in a password change (AUTH.md §8.10): the change is
 * made on the daemon's page, which signs every device out, so the session this
 * client holds is refused when it comes back -- said as signed out, and the
 * stored token dropped -- and a new sign-in is a new session. And a display
 * name (REQ-020): set, and what the daemon fans out is what the roster shows. */
static void test_password_change_frames(void) {
    mock_reset();
    ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    const char *sp = tpath("core_pw_store.db");
    unlink_db(sp);
    stc *s = sc_start_as(DANA, OCW_ROLE_OWNER, sp, &sec);
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p;
    oca_client_set_display_name(s->cl, T_DISPLAY);
    sc_step(s);
    ocw_set_display_name dn;
    CHECK(sc_read(s, OCW_MSG_SET_DISPLAY_NAME, &p) && ocw_decode_set_display_name(&p, &dn) == OCW_OK &&
          slice_is(dn.name, T_DISPLAY));
    ocw_profile_updated pu = { DANA, ocw_slice_str(T_DISPLAY) };
    FEED_STEP(s, ocw_encode_profile_updated, &pu);
    CHECK(strcmp(oca_model_user_name(m, DANA), T_DISPLAY) == 0);
    uint8_t tok[OCW_SESSION_TOKEN_LEN];
    {
        oca_store *chk = oca_store_open(sp);
        CHECK(chk != NULL);
        if (chk) { oca_store_set_secret(chk, &sec); CHECK(oca_store_load_session(chk, "127.0.0.1:7000", tok, NULL, 0) == 1); oca_store_close(chk); }
    }

    /* The page changed the password: every session is gone, this one with it. */
    oca_net_step_close(s->net);
    CHECK(sc_step(s) == 1);                   /* lost: it will reconnect with its session */
    CHECK(!m->connected && !m->signed_out);
    sc_drop(s);
    sc_feed_hello(s);
    sc_feed_error(s, OCW_ERR_AUTH_INVALID_TOKEN);
    oca_client_reconnect(s->cl);              /* cut the backoff */
    CHECK(sc_step(s) == 0);                   /* refused: nothing more to try */
    ocw_auth a;
    CHECK(sc_read(s, OCW_MSG_AUTH, &p) && ocw_decode_auth(&p, &a) == OCW_OK && a.method == OCW_AUTH_SESSION &&
          a.credential.len == OCW_SESSION_TOKEN_LEN && memcmp(a.credential.ptr, SC_SESSION, OCW_SESSION_TOKEN_LEN) == 0);
    CHECK(m->signed_out && !m->authed);
    sc_stop(s);
    {
        oca_store *chk = oca_store_open(sp);
        if (chk) { oca_store_set_secret(chk, &sec); CHECK(oca_store_load_session(chk, "127.0.0.1:7000", tok, NULL, 0) == 0); oca_store_close(chk); }
    }

    /* Signed in again, on the page: a new session, and the name put back. */
    s = sc_start_as(DANA, OCW_ROLE_OWNER, sp, &sec);
    if (!s) return;
    m = sc_model(s);
    CHECK(m->authed && !m->signed_out);
    pu.display_name = ocw_slice_str(T_DISPLAY);
    FEED_STEP(s, ocw_encode_profile_updated, &pu);
    sc_drop(s);
    oca_client_set_display_name(s->cl, "dana");
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SET_DISPLAY_NAME, &p) && ocw_decode_set_display_name(&p, &dn) == OCW_OK &&
          slice_is(dn.name, "dana"));
    pu.display_name = ocw_slice_str("dana");
    FEED_STEP(s, ocw_encode_profile_updated, &pu);
    CHECK(strcmp(oca_model_user_name(m, DANA), "dana") == 0);
    sc_stop(s);
    unlink_db(sp);
    mock_reset();
}

/* A thread's reply as the daemon sends it: live, or in the thread's replay. */
static void sc_feed_reply(stc *s, uint64_t mid, uint64_t parent, uint64_t author, const char *body,
                          uint32_t count, uint8_t also) {
    static ocw_thread_reply tr;
    memset(&tr, 0, sizeof tr);
    tr.message_id = mid; tr.channel_id = 1; tr.parent_id = parent; tr.author_id = author;
    tr.server_time = 1000 + mid; tr.reply_count = count; tr.body = ocw_slice_str(body);
    tr.also_channel = also; tr.via = ocw_slice_str("");
    FEED(s, ocw_encode_thread_reply, &tr);
    ocw_action a = { mid, 1, author, ocw_slice_str(""), 0, 0 };
    FEED(s, ocw_encode_action, &a);
}

static void sc_feed_meta(stc *s, uint64_t parent, uint32_t count) {
    ocw_thread_meta tm = { .message_id = parent, .reply_count = count, .last_reply_at = 2000 + count };
    FEED(s, ocw_encode_thread_meta, &tm);
}

/* Thread replies (REQ-060, REQ-062): a reply is SEND_REPLY to its parent;
 * one in the thread alone raises the parent's count and stays out of the main
 * scroll; one also sent to the channel is in the main scroll with its thread,
 * unread there as any message; a history that brings it twice -- the channel's
 * replay and the thread's -- holds it once; and opening the thread streams its
 * replies into the buffer, which closing empties. */
static void test_thread_reply_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_feed_msg(s, 100, 1, DANA, "hello from the core");
    sc_step(s);
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p; ocw_send_reply sr;
    oca_client_reply(s->cl, 1, 100, T_ALSO, 1);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SEND_REPLY, &p) && ocw_decode_send_reply(&p, &sr) == OCW_OK &&
          sr.channel_id == 1 && sr.parent_id == 100 && sr.also_channel == 1 && slice_is(sr.body, T_ALSO));

    /* erik's, in the thread alone. */
    sc_feed_reply(s, 101, 100, ERIK, T_REPLY, 1, 0);
    sc_feed_meta(s, 100, 1);
    sc_step(s);
    CHECK(find_msg(m, 1, 100) && find_msg(m, 1, 100)->reply_count == 1);
    CHECK(!channel_has_body(m, 1, T_REPLY));   /* a thread's alone */
    /* ...and one also sent to the channel: in the main scroll, with its thread. */
    ocw_broadcast b;
    memset(&b, 0, sizeof b);
    b.message_id = 102; b.channel_id = 1; b.author_id = ERIK; b.kind = OCW_MSG_KIND_MESSAGE;
    b.body = ocw_slice_str(T_ALSO); b.parent_id = 100;
    sc_feed_bc(s, &b);
    sc_feed_meta(s, 100, 2);
    sc_step(s);
    CHECK(find_msg(m, 1, 100) && find_msg(m, 1, 100)->reply_count == 2 && channel_has_body(m, 1, T_ALSO));
    CHECK(find_msg(m, 1, 102) && find_msg(m, 1, 102)->parent_id == 100);
    /* It counts as unread, as a message there would. */
    CHECK(channel_unread(m, 1) == 1);

    /* A new connection's history: the reply comes in the channel's replay and
     * again with its thread's, and is there once. */
    stc *s2 = sc_start();
    if (s2) {
        const oca_model *m2 = sc_model(s2);
        sc_drop(s2);
        oca_client_backfill(s2->cl, 1);
        sc_step(s2);
        CHECK(sc_count(s2, OCW_MSG_BACKFILL_REQUEST) == 1);
        sc_feed_msg(s2, 100, 1, DANA, "hello from the core");
        sc_feed_bc(s2, &b);
        sc_feed_bc(s2, &b);
        ocw_backfill_done bd = { 102, 0 };
        FEED_STEP(s2, ocw_encode_backfill_done, &bd);
        const oca_msg *r = find_msg(m2, 1, 102);
        CHECK(r && r->parent_id == 100);
        const oca_channel *c2 = oca_model_channel((oca_model *)m2, 1);
        size_t copies = 0;
        for (size_t j = 0; c2 && j < c2->n_msgs; j++) if (c2->msgs[j].message_id == 102) copies++;
        CHECK(copies == 1);
        CHECK(!channel_has_body(m2, 1, T_REPLY));
        sc_stop(s2);
    }

    /* Opening the thread streams its replies in. */
    oca_client_open_thread(s->cl, 1, 100);
    sc_step(s);
    ocw_list_thread lt;
    CHECK(sc_read(s, OCW_MSG_LIST_THREAD, &p) && ocw_decode_list_thread(&p, &lt) == OCW_OK &&
          lt.channel_id == 1 && lt.parent_id == 100);
    sc_feed_reply(s, 101, 100, ERIK, T_REPLY, 2, 0);
    sc_feed_reply(s, 102, 100, ERIK, T_ALSO, 2, 1);
    ocw_thread th = { 100, 2, 0 };
    FEED_STEP(s, ocw_encode_thread, &th);
    CHECK(m->thread_open && m->n_thread_msgs >= 1);
    int found = 0;
    for (size_t j = 0; j < m->n_thread_msgs; j++)
        if (m->thread_msgs[j].body && strcmp(m->thread_msgs[j].body, T_REPLY) == 0) found = 1;
    CHECK(found);
    oca_client_close_thread(s->cl);
    CHECK(!m->thread_open && m->n_thread_msgs == 0);
    sc_stop(s);
}

/* One page of search results: hits on messages 100 and 101 in channel 1. */
static void sc_feed_hits(stc *s, uint8_t truncated) {
    ocw_search_result_entry se[2];
    memset(se, 0, sizeof se);
    se[0].message_id = 101; se[0].channel_id = 1; se[0].author_id = DANA; se[0].snippet = ocw_slice_str("more core");
    se[1].message_id = 100; se[1].channel_id = 1; se[1].author_id = DANA; se[1].snippet = ocw_slice_str("the core");
    ocw_search_results sr = { 2, se, truncated };
    FEED_STEP(s, ocw_encode_search_results, &sr);
}

/* Search (REQ-080/081): the query goes as predicates; the hits stream
 * into the search buffer, which closing empties; limited to one conversation
 * by id, the model keeps the scope and the next page asks for the same, after
 * the last hit. */
static void test_search_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p; ocw_search q;
    oca_client_search(s->cl, "core", OCW_SEARCH_NEWEST);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SEARCH, &p) && ocw_decode_search(&p, &q) == OCW_OK &&
          slice_is(q.query, "core") && q.channel_id == 0 && q.sort == OCW_SEARCH_NEWEST);
    sc_feed_hits(s, 0);
    CHECK(m->search_open && m->n_search >= 1);
    int found = 0;
    for (size_t j = 0; j < m->n_search; j++) if (m->search_results[j].message_id == 100) found = 1;
    CHECK(found);
    oca_client_close_search(s->cl);
    CHECK(!m->search_open && m->n_search == 0);
    oca_client_search_in(s->cl, "core", OCW_SEARCH_NEWEST, 1);
    CHECK(m->search_scope == 1);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SEARCH, &p) && ocw_decode_search(&p, &q) == OCW_OK && q.channel_id == 1);
    sc_feed_hits(s, 1);
    CHECK(m->search_open && m->n_search >= 1);
    int elsewhere = 0;
    found = 0;
    for (size_t j = 0; j < m->n_search; j++) {
        if (m->search_results[j].channel_id != 1) elsewhere = 1;
        if (m->search_results[j].message_id == 100) found = 1;
    }
    CHECK(found && !elsewhere);
    oca_client_search_more(s->cl);
    CHECK(m->search_scope == 1);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SEARCH, &p) && ocw_decode_search(&p, &q) == OCW_OK && q.channel_id == 1 &&
          q.before_id == 100 && slice_is(q.query, "core"));
    oca_client_close_search(s->cl);
    sc_stop(s);
}

/* A channel made, one joined, a DM opened: each asked for, and the
 * CHANNEL_INFO the daemon answers with is what the list shows -- joined, and
 * the DM carrying its peer. */
static void test_channel_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_feed_info(s, 8, "open-room", OCW_CHANNEL_KIND, 0, 0);
    sc_step(s);
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p;
    oca_client_create_channel(s->cl, "war-room");
    sc_step(s);
    ocw_create_channel cc;
    CHECK(sc_read(s, OCW_MSG_CREATE_CHANNEL, &p) && ocw_decode_create_channel(&p, &cc) == OCW_OK &&
          slice_is(cc.name, "war-room"));
    sc_feed_info(s, 7, "war-room", OCW_CHANNEL_KIND, 1, 0);
    sc_step(s);
    CHECK(channel_named(m, "war-room") == 7);
    CHECK(oca_model_channel((oca_model *)m, 8) && !oca_model_channel((oca_model *)m, 8)->joined);
    oca_client_join_channel(s->cl, 8);
    sc_step(s);
    ocw_channel_ref cr;
    CHECK(sc_read(s, OCW_MSG_JOIN_CHANNEL, &p) && ocw_decode_join_channel(&p, &cr) == OCW_OK && cr.channel_id == 8);
    sc_feed_info(s, 8, "open-room", OCW_CHANNEL_KIND, 1, 0);
    sc_step(s);
    CHECK(oca_model_channel((oca_model *)m, 8) && oca_model_channel((oca_model *)m, 8)->joined);
    oca_client_open_dm(s->cl, ERIK, 0);
    sc_step(s);
    ocw_open_dm od;
    CHECK(sc_read(s, OCW_MSG_OPEN_DM, &p) && ocw_decode_open_dm(&p, &od) == OCW_OK && od.user_id == ERIK);
    sc_feed_info(s, 9, "", OCW_CHANNEL_KIND_DM, 1, ERIK);
    sc_step(s);
    CHECK(dm_with_peer(m, ERIK) == 9);
    sc_stop(s);
}

/* History and logout: a backfill of a channel from nothing replays it,
 * each message with its author's name; a logout says so and ends the
 * connection, which is not taken up again. */
static void test_logout_frames(void) {
    stc *s = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p;
    oca_client_backfill(s->cl, 1);
    sc_step(s);
    ocw_cursor cur[4]; uint16_t nc = 0;
    CHECK(sc_read(s, OCW_MSG_BACKFILL_REQUEST, &p) && ocw_decode_backfill_request(&p, cur, 4, &nc) == OCW_OK &&
          nc == 1 && cur[0].channel_id == 1 && cur[0].after_message_id == 0);
    sc_feed_msg(s, 100, 1, DANA, "hello from the core");
    sc_feed_msg(s, 103, 1, DANA, "second line for history");
    ocw_backfill_done bd = { 103, 0 };
    FEED_STEP(s, ocw_encode_backfill_done, &bd);
    CHECK(channel_has_body(m, 1, "hello from the core") && channel_has_body(m, 1, "second line for history"));
    CHECK(channel_has_named(m, 1, "second line for history", "dana"));
    oca_client_logout(s->cl, OCW_LOGOUT_THIS);
    CHECK(sc_step(s) == 0);
    ocw_logout lo;
    /* contract: this session named by its token (PROTOCOL.md §4.4); without
     * it the daemon revokes nothing and the session outlives the sign-out. */
    CHECK(sc_read(s, OCW_MSG_LOGOUT, &p) && ocw_decode_logout(&p, &lo) == OCW_OK && lo.scope == OCW_LOGOUT_THIS &&
          lo.session_token.len == OCW_SESSION_TOKEN_LEN && memcmp(lo.session_token.ptr, SC_SESSION, OCW_SESSION_TOKEN_LEN) == 0);
    CHECK(!m->connected);
    CHECK(oca_net_step_connections(s->net) == 1);
    sc_stop(s);
}

/* The daemon's side of one upload, played: UPLOAD_BEGIN read (the file's name
 * into `name`, its declared size into `*declared`), UPLOAD_READY for `aid` with
 * chunks of `chunk` bytes and a window of `win` of them, each window acked as
 * it is used, and UPLOAD_OK once it ends. The bytes, as they came, into `*got`
 * (heap) and `*len`. 1 if the client stayed inside every window and sent the
 * size it declared, in order. */
/* The description the last UPLOAD_BEGIN declared (an image's). */
static char g_sc_upload_alt[OCW_ALT_TEXT_MAX + 1];
static int sc_serve_upload(stc *s, uint64_t aid, uint32_t chunk, uint32_t win,
                           char *name, size_t ncap, char *mime, size_t mcap, uint64_t *declared,
                           uint8_t **got, size_t *len) {
    ocw_rbuf p; ocw_upload_begin ub;
    sc_step(s);
    if (!sc_read(s, OCW_MSG_UPLOAD_BEGIN, &p) || ocw_decode_upload_begin(&p, &ub) != OCW_OK) return 0;
    snprintf(g_sc_upload_alt, sizeof g_sc_upload_alt, "%.*s", (int)ub.alt.len, (const char *)ub.alt.ptr);
    if (name) snprintf(name, ncap, "%.*s", (int)ub.filename.len, (const char *)ub.filename.ptr);
    if (mime) snprintf(mime, mcap, "%.*s", (int)ub.mime.len, (const char *)ub.mime.ptr);
    if (declared) *declared = ub.total_size;
    uint64_t total = ub.total_size;
    uint8_t *buf = malloc(total ? total : 1);
    if (!buf) return 0;
    size_t have = 0;
    uint32_t seq = 0;
    int ok = 1;
    ocw_upload_ready rd = { aid, chunk, chunk * win };
    FEED_STEP(s, ocw_encode_upload_ready, &rd);
    for (;;) {
        uint32_t sent = 0;
        ocw_upload_chunk uc;
        while (sc_read(s, OCW_MSG_UPLOAD_CHUNK, &p)) {
            if (ocw_decode_upload_chunk(&p, &uc) != OCW_OK || uc.attachment_id != aid || uc.seq != seq ||
                uc.data.len > chunk || have + uc.data.len > total) { ok = 0; break; }
            memcpy(buf + have, uc.data.ptr, uc.data.len);
            have += uc.data.len;
            seq++;
            sent++;
        }
        if (!ok || sent > win) { ok = 0; break; }
        if (sc_read(s, OCW_MSG_UPLOAD_END, &p)) {
            ok = have == total;
            ocw_upload_ok uok = { aid, total, ocw_slice_str("") };
            FEED_STEP(s, ocw_encode_upload_ok, &uok);
            break;
        }
        if (!sent) { ok = 0; break; }     /* stalled inside its window */
        ocw_upload_ack ack = { aid, seq };
        FEED_STEP(s, ocw_encode_upload_ack, &ack);
    }
    *got = buf;
    *len = have;
    return ok;
}

/* The daemon's side of one download of `aid`: DOWNLOAD_BEGIN read, and `data`
 * sent in chunks of `chunk` bytes, between DOWNLOAD_INFO and DOWNLOAD_END. */
static int sc_serve_download(stc *s, uint64_t aid, const uint8_t *data, size_t len, size_t chunk) {
    ocw_rbuf p; ocw_download_begin db;
    sc_step(s);
    if (!sc_read(s, OCW_MSG_DOWNLOAD_BEGIN, &p) || ocw_decode_download_begin(&p, &db) != OCW_OK ||
        db.attachment_id != aid) return 0;
    ocw_download_info di = { aid, ocw_slice_str("f"), ocw_slice_str("application/octet-stream"), len, ocw_slice_str("") };
    FEED(s, ocw_encode_download_info, &di);
    uint32_t seq = 0;
    for (size_t off = 0; off < len; off += chunk) {
        ocw_download_chunk dc = { aid, seq++, { data + off, len - off < chunk ? len - off : chunk } };
        FEED(s, ocw_encode_download_chunk, &dc);
    }
    ocw_download_end de = { aid };
    FEED_STEP(s, ocw_encode_download_end, &de);
    return 1;
}

/* A message with files as the daemon fans it out. */
static void sc_feed_files_msg(stc *s, uint64_t mid, const char *body, const ocw_attach_entry *at, uint16_t n) {
    static ocw_broadcast b;
    memset(&b, 0, sizeof b);
    b.message_id = mid; b.channel_id = 1; b.author_id = DANA; b.kind = OCW_MSG_KIND_MESSAGE;
    b.body = ocw_slice_str(body);
    b.n_attach = n;
    for (uint16_t i = 0; i < n; i++) b.attach[i] = at[i];
    sc_feed_bc(s, &b);
}

/* `data` as the whole of the file at `path`: 0, or -1. */
static int write_file(const char *path, const uint8_t *data, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int ok = fwrite(data, 1, n, f) == n;
    return fclose(f) == 0 && ok ? 0 : -1;
}

/* Attachments (REQ-140/141): an upload streams the file inside the window
 * the daemon gives, acked as it goes, and once it is up links it into a SEND;
 * the message that comes back carries its name and size; downloaded by id,
 * the bytes land in the file whole. Small sizes: a few chunks, a window of two. */
static void test_upload_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    const size_t N = 2500;
    uint8_t blob[2500];
    for (size_t k = 0; k < N; k++) blob[k] = (uint8_t)((k * 7 + 3) % 251);
    const char *src = tpath("core_upload.bin"), *dst = tpath("core_download.bin");
    unlink(dst);
    CHECK(write_file(src, blob, N) == 0);
    oca_client_upload(s->cl, 1, src);
    char name[128], mime[64]; uint64_t declared = 0; uint8_t *got = NULL; size_t len = 0;
    CHECK(sc_serve_upload(s, 55, 400, 2, name, sizeof name, mime, sizeof mime, &declared, &got, &len));
    CHECK(strcmp(name, "core_upload.bin") == 0 && declared == N);
    CHECK(len == N && got && memcmp(got, blob, N) == 0);
    free(got);
    ocw_rbuf p; ocw_send snd;
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK &&
          snd.channel_id == 1 && snd.n_attach == 1 && snd.attach_ids[0] == 55 && snd.body.len == 0);
    ocw_attach_entry at; memset(&at, 0, sizeof at);
    at.id = 55; at.filename = ocw_slice_str("core_upload.bin"); at.mime = ocw_slice_str("application/octet-stream");
    at.size = N; at.title = at.language = ocw_slice_str("");
    sc_feed_files_msg(s, 110, "", &at, 1);
    sc_step(s);
    char fn[128] = {0}; uint64_t asz = 0;
    uint64_t aid = channel_attach(m, 1, fn, sizeof fn, &asz);
    CHECK(aid == 55 && asz == N && strcmp(fn, "core_upload.bin") == 0);
    oca_client_download(s->cl, aid, dst);
    CHECK(sc_serve_download(s, 55, blob, N, 1000));
    CHECK(file_matches(dst, blob, N));
    unlink(src); unlink(dst);
    sc_stop(s);
}

/* One row of the files list. */
static void sc_feed_file(stc *s, uint64_t aid, uint64_t created) {
    ocw_file_entry fe; memset(&fe, 0, sizeof fe);
    fe.attachment_id = aid; fe.channel_id = 1; fe.message_id = 100 + aid; fe.uploader_id = DANA;
    fe.size = 1; fe.created_at = created;
    fe.filename = ocw_slice_str("page.bin"); fe.mime = ocw_slice_str("application/octet-stream");
    FEED(s, ocw_encode_file_entry, &fe);
}

/* My file folders (REQ-143): FILE_FOLDERS replaces the model's whole; a
 * change asked for goes as SET_FILE_FOLDER or FILE_FOLDER_ITEM; a folder's
 * files are asked for by folder, and its "more" carries the folder too. */
static void test_file_folder_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p;
    ocw_file_folder_entry e[2] = { { 5, ocw_slice_str("Contracts"), 0, 2, 0 }, { 8, ocw_slice_str("Design"), 1, 0, 0 } };
    ocw_file_folders ff = { 2, e, 0, NULL };
    FEED_STEP(s, ocw_encode_file_folders, &ff);
    CHECK(m->n_file_folders == 2 && m->file_folders[0].id == 5 && !strcmp(m->file_folders[0].name, "Contracts") &&
          m->file_folders[0].count == 2 && m->file_folders[1].position == 1);
    ocw_file_folders one = { 1, &e[1], 0, NULL };
    FEED_STEP(s, ocw_encode_file_folders, &one);
    CHECK(m->n_file_folders == 1 && m->file_folders[0].id == 8);
    /* Starred and Recent by their kinds, and which files are starred; the next one says it all again. */
    ocw_file_folder_entry rs[3] = { { 11, ocw_slice_str("Starred"), 0, 2, OCW_FOLDER_KIND_STARRED },
                                    { 12, ocw_slice_str("Recent"), 0, 1, OCW_FOLDER_KIND_RECENT }, e[1] };
    const uint64_t star[2] = { 77, 79 };
    ocw_file_folders res = { 3, rs, 2, star };
    FEED_STEP(s, ocw_encode_file_folders, &res);
    CHECK(m->n_file_folders == 3 && m->file_folders[0].kind == OCW_FOLDER_KIND_STARRED && m->file_folders[1].kind == OCW_FOLDER_KIND_RECENT &&
          oca_model_file_starred(m, 77) && oca_model_file_starred(m, 79) && !oca_model_file_starred(m, 78));
    FEED_STEP(s, ocw_encode_file_folders, &one);
    CHECK(!oca_model_file_starred(m, 77) && m->n_file_folders == 1);
    for (int k = 0; k < 3; k++) {
        static const uint8_t OP[3] = { OCW_FOLDER_ITEM_STAR, OCW_FOLDER_ITEM_UNSTAR, OCW_FOLDER_ITEM_OPENED };
        if (k == 2) oca_client_file_opened(s->cl, 77); else oca_client_file_star(s->cl, 77, !k);
        sc_step(s);
        ocw_file_folder_item it;
        CHECK(sc_read(s, OCW_MSG_FILE_FOLDER_ITEM, &p) && ocw_decode_file_folder_item(&p, &it) == OCW_OK &&
              it.op == OP[k] && it.folder_id == 0 && it.attachment_id == 77);
    }

    oca_client_file_folder(s->cl, OCW_FOLDER_RENAME, 8, "Design reviews", 0);
    sc_step(s);
    ocw_set_file_folder sf;
    CHECK(sc_read(s, OCW_MSG_SET_FILE_FOLDER, &p) && ocw_decode_set_file_folder(&p, &sf) == OCW_OK &&
          sf.op == OCW_FOLDER_RENAME && sf.folder_id == 8 && sf.name.len == 14 && !memcmp(sf.name.ptr, "Design reviews", 14));
    oca_client_folder_item(s->cl, OCW_FOLDER_ITEM_ADD, 8, 77);
    sc_step(s);
    ocw_file_folder_item fi;
    CHECK(sc_read(s, OCW_MSG_FILE_FOLDER_ITEM, &p) && ocw_decode_file_folder_item(&p, &fi) == OCW_OK &&
          fi.op == OCW_FOLDER_ITEM_ADD && fi.folder_id == 8 && fi.attachment_id == 77);

    ocw_list_files lf;
    oca_client_list_folder_files(s->cl, 8);
    sc_step(s);
    CHECK(m->filelist_open && m->filelist_folder == 8);
    CHECK(sc_read(s, OCW_MSG_LIST_FILES, &p) && ocw_decode_list_files(&p, &lf) == OCW_OK &&
          lf.folder_id == 8 && lf.channel_id == 0 && lf.before_ms == 0);
    sc_feed_file(s, 4, 4000);
    ocw_files fe = { 0, 1, 1 };
    FEED_STEP(s, ocw_encode_files, &fe);
    CHECK(m->n_files == 1 && m->files_more == 1);
    oca_client_list_files_more(s->cl);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_LIST_FILES, &p) && ocw_decode_list_files(&p, &lf) == OCW_OK &&
          lf.folder_id == 8 && lf.before_ms == 4000 && lf.before_id == 4);
    /* A channel's list after it is not the folder's. */
    oca_client_list_files(s->cl, 1);
    CHECK(m->filelist_folder == 0);
    sc_stop(s);
}

/* The files list pages (REQ-143): the first page says there are more, the
 * next is asked for after the last row held -- its time and id -- and appends
 * without a row twice; the last page says so, and asking again sends nothing. */
static void test_file_paging_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p; ocw_list_files lf;
    oca_client_list_files(s->cl, 1);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_LIST_FILES, &p) && ocw_decode_list_files(&p, &lf) == OCW_OK &&
          lf.channel_id == 1 && lf.before_ms == 0 && lf.before_id == 0);
    sc_feed_file(s, 4, 4000);
    sc_feed_file(s, 3, 3000);
    ocw_files ff = { 1, 2, 1 };
    FEED_STEP(s, ocw_encode_files, &ff);
    CHECK(!m->filelist_loading && m->n_files == 2 && m->files_more == 1);
    CHECK(m->files[0].created_at >= m->files[1].created_at);
    uint64_t seen[2] = { m->files[0].id, m->files[1].id };
    oca_client_list_files_more(s->cl);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_LIST_FILES, &p) && ocw_decode_list_files(&p, &lf) == OCW_OK &&
          lf.channel_id == 1 && lf.before_ms == 3000 && lf.before_id == 3);
    sc_feed_file(s, 2, 2000);
    sc_feed_file(s, 1, 1000);
    ff.more = 0;
    FEED_STEP(s, ocw_encode_files, &ff);
    CHECK(!m->filelist_loading && m->n_files == 4);
    int repeated = 0;
    for (size_t i = 2; i < m->n_files; i++)
        for (size_t j = 0; j < 2; j++) if (m->files[i].id == seen[j]) repeated = 1;
    CHECK(!repeated);
    CHECK(m->files_more == 0);
    oca_client_list_files_more(s->cl);
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_LIST_FILES) == 0 && m->n_files == 4);
    sc_stop(s);
}

/* A preview the daemon has at `rung`: `img` sent as it. */
static void sc_feed_preview(stc *s, uint64_t aid, uint8_t rung, const uint8_t *img, size_t n, uint32_t w, uint32_t h) {
    ocw_preview_info pi = { aid, rung, w, h, ocw_slice_str("image/jpeg"), n };
    FEED(s, ocw_encode_preview_info, &pi);
    uint32_t seq = 0;
    for (size_t off = 0; off < n; off += 1000) {
        ocw_preview_chunk pc = { aid, rung, seq++, { img + off, n - off < 1000 ? n - off : 1000 } };
        FEED(s, ocw_encode_preview_chunk, &pc);
    }
    ocw_preview_end pe = { aid, rung };
    FEED_STEP(s, ocw_encode_preview_end, &pe);
}

/* Image previews (ARCH-137): two pictures posted as one message, each
 * uploaded under its type; asked for at the rung it is drawn at, a JPEG comes
 * back as the preview the daemon made at that rung; a PNG the daemon made none
 * of comes back as itself, whichever rung was asked, with nothing said; and the
 * original is still there whole for saving. Small images. */
static void test_preview_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    size_t jn = 0, pn = 0, in_n = 0, ex_n = 0;
    uint8_t *jpg = sample_jpeg(64, 48, &jn), *png = sample_png(12, 9, 0, &pn);
    uint8_t *inl = sample_jpeg(24, 18, &in_n), *exp = sample_jpeg(48, 36, &ex_n);
    CHECK(jpg && png && inl && exp);
    if (!jpg || !png || !inl || !exp) { free(jpg); free(png); free(inl); free(exp); sc_stop(s); return; }
    const char *jpath = tpath("core_preview.jpg"), *ppath = tpath("core_preview.png");
    CHECK(write_file(jpath, jpg, jn) == 0 && write_file(ppath, png, pn) == 0);
    const char *paths[2] = { jpath, ppath };
    CHECK(oca_client_post_files(s->cl, 1, 0, paths, 2, "two pictures", 0) != 0);
    char name[128], mime[64]; uint8_t *got = NULL; size_t len = 0;
    CHECK(sc_serve_upload(s, 61, 4096, 4, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
    CHECK(strcmp(mime, "image/jpeg") == 0 && len == jn);
    free(got);
    CHECK(sc_serve_upload(s, 62, 4096, 4, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
    CHECK(strcmp(mime, "image/png") == 0 && len == pn);
    free(got);
    ocw_rbuf p; ocw_send snd;
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK && snd.n_attach == 2 &&
          snd.attach_ids[0] == 61 && snd.attach_ids[1] == 62 && slice_is(snd.body, "two pictures"));

    /* The JPEG at each rung: the preview made for it. */
    int asked = 0;
    CHECK(!image_is(s->cl, 61, OCW_PREVIEW_RUNG_INLINE_WIRE, 24, 18, &asked));   /* asked, not yet here */
    sc_step(s);
    ocw_preview_begin pb;
    CHECK(sc_read(s, OCW_MSG_PREVIEW_BEGIN, &p) && ocw_decode_preview_begin(&p, &pb) == OCW_OK &&
          pb.attachment_id == 61 && pb.rung == OCW_PREVIEW_RUNG_INLINE_WIRE);
    sc_feed_preview(s, 61, OCW_PREVIEW_RUNG_INLINE_WIRE, inl, in_n, 24, 18);
    CHECK(image_is(s->cl, 61, OCW_PREVIEW_RUNG_INLINE_WIRE, 24, 18, &asked));
    asked = 0;
    CHECK(!image_is(s->cl, 61, OCW_PREVIEW_RUNG_EXPANDED_WIRE, 48, 36, &asked));
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_PREVIEW_BEGIN, &p) && ocw_decode_preview_begin(&p, &pb) == OCW_OK &&
          pb.rung == OCW_PREVIEW_RUNG_EXPANDED_WIRE);
    sc_feed_preview(s, 61, OCW_PREVIEW_RUNG_EXPANDED_WIRE, exp, ex_n, 48, 36);
    CHECK(image_is(s->cl, 61, OCW_PREVIEW_RUNG_EXPANDED_WIRE, 48, 36, &asked));
    /* The PNG has none: the original, at whichever rung, and nothing said. */
    uint32_t errs = sc_model(s)->error_seq;
    for (uint8_t rung = 1; rung <= 2; rung++) {
        oca_client_fetch_image(s->cl, 62, rung);
        sc_step(s);
        CHECK(sc_read(s, OCW_MSG_PREVIEW_BEGIN, &p));
        ocw_error er = { OCW_ERR_PREVIEW_MISSING, 0, ocw_slice_str(""), ocw_slice_str("no preview") };
        FEED(s, ocw_encode_error, &er);
        CHECK(sc_serve_download(s, 62, png, pn, 1000));
        size_t n = 0; uint8_t gotr = 0;
        uint8_t *d = take_image(s->cl, 62, &n, &gotr);
        CHECK(d && gotr == rung && n == pn && memcmp(d, png, pn) == 0);   /* the original */
        free(d);
    }
    CHECK(sc_model(s)->error_seq == errs);
    /* The original is still there, whole, for saving. */
    oca_client_fetch_attachment(s->cl, 61);
    CHECK(sc_serve_download(s, 61, jpg, jn, 1000));
    size_t n = 0;
    uint8_t *d = take_fetched(s->cl, 61, &n);
    CHECK(d && n == jn && memcmp(d, jpg, jn) == 0);
    free(d);
    unlink(jpath); unlink(ppath);
    free(jpg); free(png); free(inl); free(exp);
    sc_stop(s);
}

/* A fetch that ended with nothing, taken: 1 when it was the one told of, and the only one. */
static int only_missing(stc *s, uint64_t id, uint8_t rung) {
    uint64_t got = 0; uint8_t at = 0, more = 0; uint64_t other = 0;
    oca_model *m = (oca_model *)oca_client_model(s->cl);
    return oca_model_take_missing(m, &got, &at) && got == id && at == rung && !oca_model_take_missing(m, &other, &more);
}

/* A fetch refused as the daemon does it, naming the attachment. */
static void sc_feed_refusal(stc *s, uint16_t code, uint64_t id) {
    uint8_t at[8];
    for (int i = 0; i < 8; i++) at[i] = (uint8_t)(id >> (56 - 8 * i));
    ocw_error er = { code, 0, { at, 8 }, ocw_slice_str("transfer error") };
    FEED_STEP(s, ocw_encode_error, &er);
}

/* Every fetch into memory ends by being told of: its bytes, or that there are none, whatever
 * the daemon's reason. A lost connection is not an end; the fetch goes out again on the next. */
static void test_fetches_answered(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    oca_model *m = (oca_model *)oca_client_model(s->cl);
    static const uint16_t WHY[] = { OCW_ERR_PREVIEW_MISSING, OCW_ERR_ATTACHMENT_GONE, OCW_ERR_UNKNOWN_ATTACHMENT, OCW_ERR_TRANSFER_PROTOCOL, OCW_ERR_INTERNAL };
    uint64_t id; uint8_t rung; ocw_rbuf p;
    for (size_t k = 0; k < sizeof WHY / sizeof WHY[0]; k++) {
        oca_client_fetch_page(s->cl, 70, 4);
        sc_step(s);
        CHECK(sc_read(s, OCW_MSG_PREVIEW_PAGE, &p) && !oca_model_take_missing(m, &id, &rung));   /* asked, and nothing said yet */
        sc_feed_refusal(s, WHY[k], 70);
        CHECK(only_missing(s, OCA_PAGE_ID(70, 4), OCW_PREVIEW_RUNG_PAGE_WIRE));
        oca_client_fetch_pdf(s->cl, 70);
        sc_step(s);
        CHECK(sc_read(s, OCW_MSG_PREVIEW_BEGIN, &p));
        sc_feed_refusal(s, WHY[k], 70);
        CHECK(only_missing(s, 70, OCW_PREVIEW_RUNG_INLINE_WIRE));
        if (!k) continue;                                        /* an image's has its original in its place */
        oca_client_fetch_image(s->cl, 71, OCW_PREVIEW_RUNG_EXPANDED_WIRE);
        sc_step(s);
        CHECK(sc_read(s, OCW_MSG_PREVIEW_BEGIN, &p));
        sc_feed_refusal(s, WHY[k], 71);
        CHECK(only_missing(s, 71, OCW_PREVIEW_RUNG_EXPANDED_WIRE));
        oca_client_fetch_attachment(s->cl, 72);
        sc_step(s);
        CHECK(sc_read(s, OCW_MSG_DOWNLOAD_BEGIN, &p));
        sc_feed_refusal(s, WHY[k], 72);
        CHECK(only_missing(s, 72, 0));
    }
    /* Cut short: no picture, and said. */
    oca_client_fetch_image(s->cl, 71, OCW_PREVIEW_RUNG_INLINE_WIRE);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_PREVIEW_BEGIN, &p));
    ocw_preview_info pi = { 71, OCW_PREVIEW_RUNG_INLINE_WIRE, 10, 10, ocw_slice_str("image/png"), 500 };
    FEED(s, ocw_encode_preview_info, &pi);
    ocw_preview_end pe = { 71, OCW_PREVIEW_RUNG_INLINE_WIRE };
    FEED_STEP(s, ocw_encode_preview_end, &pe);
    CHECK(only_missing(s, 71, OCW_PREVIEW_RUNG_INLINE_WIRE));

    /* Nobody wants the document's pages any more: the daemon is told, what waited is forgotten,
     * nothing is said of either, and the next page goes out on the answer and not before. */
    oca_client_fetch_page(s->cl, 70, 1);
    oca_client_fetch_page(s->cl, 70, 2);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_PREVIEW_PAGE, &p));
    oca_client_drop_pages(s->cl, 70);
    oca_client_fetch_page(s->cl, 70, 1);
    sc_step(s);
    ocw_transfer_cancel tc = { 0 };
    CHECK(sc_read(s, OCW_MSG_TRANSFER_CANCEL, &p) && ocw_decode_transfer_cancel(&p, &tc) == OCW_OK && tc.attachment_id == 70);
    CHECK(sc_count(s, OCW_MSG_PREVIEW_PAGE) == 0);
    sc_feed_refusal(s, OCW_ERR_PREVIEW_MISSING, 70);
    ocw_preview_page pp = { 0 };
    CHECK(!oca_model_take_missing(m, &id, &rung));
    CHECK(sc_read(s, OCW_MSG_PREVIEW_PAGE, &p) && ocw_decode_preview_page(&p, &pp) == OCW_OK && pp.page == 1 && sc_count(s, OCW_MSG_PREVIEW_PAGE) == 0);

    /* The connection goes while it waits: nothing said, and asked for again on the next. */
    oca_net_step_close(s->net);
    CHECK(sc_step(s) == 1 && !oca_model_take_missing(m, &id, &rung));
    sc_drop(s);
    sc_feed_signin(s, DANA, OCW_ROLE_OWNER, NULL);
    oca_client_reconnect(s->cl);
    sc_step(s);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_PREVIEW_PAGE, &p) && ocw_decode_preview_page(&p, &pp) == OCW_OK && pp.attachment_id == 70 && pp.page == 1);
    sc_feed_refusal(s, OCW_ERR_PREVIEW_MISSING, 70);
    CHECK(only_missing(s, OCA_PAGE_ID(70, 1), OCW_PREVIEW_RUNG_PAGE_WIRE));
    sc_stop(s);
}

/* The daemon has the message `idem` names. */
static void sc_ack(stc *s, const uint8_t *idem, uint64_t cid) {
    ocw_send_ack ack; memset(&ack, 0, sizeof ack);
    memcpy(ack.idem, idem, OCW_IDEM_SIZE);
    ack.channel_id = cid; ack.message_id = 5000; ack.server_time = 1;
    FEED_STEP(s, ocw_encode_send_ack, &ack);
}

/* The video message the daemon was asked to post: ATTACH_MEDIA_SET read,
 * ATTACH_MEDIA_OK answered, and the SEND that posts it read and acknowledged. 1 if all three
 * were as `aid`, `poster` and the message's `body` say. */
static int sc_serve_video_post(stc *s, uint64_t aid, uint64_t poster, uint32_t dur, uint16_t w, uint16_t h,
                               const char *body) {
    ocw_rbuf p; ocw_attach_media_set ms;
    if (!sc_read(s, OCW_MSG_ATTACH_MEDIA_SET, &p) || ocw_decode_attach_media_set(&p, &ms) != OCW_OK) return 0;
    int ok = ms.attachment_id == aid && ms.media_kind == OCW_MEDIA_VIDEO_MESSAGE && ms.duration_ms == dur &&
             ms.width == w && ms.height == h && ms.poster_id == poster;
    ocw_attach_media_ok mo = { aid };
    FEED_STEP(s, ocw_encode_attach_media_ok, &mo);
    ocw_send snd;
    if (!sc_read(s, OCW_MSG_SEND, &p) || ocw_decode_send(&p, &snd) != OCW_OK) return 0;
    ok = ok && snd.n_attach == 1 && snd.attach_ids[0] == aid && slice_is(snd.body, body);
    sc_ack(s, snd.idem, snd.channel_id);
    return ok;
}

/* Whether `name` is a recording's upload name: "<who>-video-<YYYYMMDDHHMMSS>"
 * and then `ext`, so a saved copy says whose and when and overwrites nothing. */
static int video_name_is(const char *name, const char *ext) {
    const char *v = strstr(name, "-video-");
    if (!v || v == name) return 0;
    const char *d = v + 7;
    for (int i = 0; i < 14; i++) if (d[i] < '0' || d[i] > '9') return 0;
    return strcmp(d + 14, ext) == 0;
}

/* May I start a call from here (REQ-301): from everywhere, but a channel kept
 * to its managers and admins, where a member may not unless a manager of it
 * and an owner may, and one kept to nobody, where no one may. */
static void test_may_call(void) {
    for (int as_owner = 0; as_owner < 2; as_owner++) {
        stc *s = as_owner ? sc_start() : sc_start_as(ERIK, OCW_ROLE_MEMBER, NULL, NULL);
        if (!s) return;
        sc_drop(s);
        const oca_model *m = sc_model(s);
        static ocw_channel_info ci;
        memset(&ci, 0, sizeof ci);
        ci.channel_id = 61; ci.kind = OCW_CHANNEL_KIND; ci.name = ocw_slice_str("all-hands");
        ci.is_public = 1; ci.joined = 1; ci.topic = ocw_slice_str("");
        FEED_STEP(s, ocw_encode_channel_info, &ci);
        CHECK(oca_model_may_call(m, 61));                         /* everyone, to start */
        ci.call_policy = OCW_CALLS_MANAGERS;
        FEED_STEP(s, ocw_encode_channel_info, &ci);
        CHECK(oca_model_may_call(m, 61) == as_owner);             /* the owner may; a member not */
        CHECK(oca_model_may_call(m, 1));                          /* elsewhere, as before */
        if (!as_owner) {                                          /* made its manager: may */
            ci.n_managers = 1; ci.managers[0] = ERIK;
            FEED_STEP(s, ocw_encode_channel_info, &ci);
            CHECK(oca_model_may_call(m, 61));
        }
        ci.call_policy = OCW_CALLS_NOBODY;                        /* nobody: not even them */
        FEED_STEP(s, ocw_encode_channel_info, &ci);
        CHECK(!oca_model_may_call(m, 61));
        sc_stop(s);
    }
}

/* An audio clip (REQ-273): its MP4 up as audio/mp4 named "<who>-audio-<when>.m4a",
 * marked an audio clip with its length alone, posted in its thread; what comes
 * back is said as an audio clip with its length; a clip past the length cap
 * is refused before anything goes out. */
static void test_audio_clip_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    const size_t AN = 2500;
    uint8_t *clip = malloc(AN), copy[2500];
    CHECK(clip != NULL);
    if (!clip) { sc_stop(s); return; }
    for (size_t k = 0; k < AN; k++) clip[k] = (uint8_t)(k * 7u + 3u);
    memcpy(copy, clip, AN);
    uint8_t *toolong = malloc(10);
    CHECK(oca_client_post_audio_clip(s->cl, 1, 0, toolong, 10, OCW_MEDIA_MAX_DURATION_MS + 1, "", 0) == 0);
    uint64_t tag = oca_client_post_audio_clip(s->cl, 1, 900, clip, AN, 42000, "listen", 0);
    CHECK(tag != 0);
    char name[128], mime[64]; uint8_t *got = NULL; size_t len = 0;
    CHECK(sc_serve_upload(s, 81, 1024, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
    CHECK(!strcmp(mime, "audio/mp4") && len == AN && got && !memcmp(got, copy, AN));
    const char *a = strstr(name, "-audio-");
    CHECK(a && a != name && strlen(a) == 7 + 14 + 4 && !strcmp(a + 21, ".m4a"));
    free(got);
    ocw_rbuf p; ocw_attach_media_set ms;
    CHECK(sc_read(s, OCW_MSG_ATTACH_MEDIA_SET, &p) && ocw_decode_attach_media_set(&p, &ms) == OCW_OK &&
          ms.attachment_id == 81 && ms.media_kind == OCW_MEDIA_AUDIO_CLIP && ms.duration_ms == 42000 &&
          ms.width == 0 && ms.height == 0 && ms.poster_id == 0);
    ocw_attach_media_ok mo = { 81 };
    FEED_STEP(s, ocw_encode_attach_media_ok, &mo);
    ocw_send_reply sr;
    CHECK(sc_read(s, OCW_MSG_SEND_REPLY, &p) && ocw_decode_send_reply(&p, &sr) == OCW_OK && sr.parent_id == 900 &&
          sr.n_attach == 1 && sr.attach_ids[0] == 81 && slice_is(sr.body, "listen"));
    CHECK(sc_count(s, OCW_MSG_UPLOAD_BEGIN) == 0);   /* the refused one never went out */
    sc_ack(s, sr.idem, 1);
    CHECK(m->media_posted_tag == tag);
    /* What comes back: said as an audio clip, with its length. */
    ocw_attach_entry at; memset(&at, 0, sizeof at);
    at.id = 81; at.filename = ocw_slice_str("dana-audio-20261202093000.m4a"); at.mime = ocw_slice_str("audio/mp4");
    at.size = AN; at.media_kind = OCW_MEDIA_AUDIO_CLIP; at.duration_ms = 42000;
    at.title = at.language = ocw_slice_str("");
    sc_feed_files_msg(s, 121, "", &at, 1);
    sc_step(s);
    const oca_msg *am = NULL;
    for (size_t i = 0; i < m->n_channels; i++)
        for (size_t j = 0; m->channels[i].channel_id == 1 && j < m->channels[i].n_msgs; j++)
            if (m->channels[i].msgs[j].n_attach && m->channels[i].msgs[j].attach[0].media_kind == OCW_MEDIA_AUDIO_CLIP)
                am = &m->channels[i].msgs[j];
    CHECK(am && am->attach[0].duration_ms == 42000);
    if (am) {
        char prev[96];
        oca_model_msg_preview(m, am, prev, sizeof prev);
        CHECK(strstr(prev, "Audio clip (0:42)") != NULL);
    }
    sc_stop(s);
}

/* A snippet edited (REQ-226): the new text uploaded and marked as a snippet's
 * is; then EDIT_SNIPPET, not a message, names the message and the snippet it
 * replaces; SNIPPET_EDITED puts the new one in the old one's place, edited. */
static void test_snippet_edit_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_attach_entry at; memset(&at, 0, sizeof at);
    at.id = 41; at.filename = ocw_slice_str("notes.txt"); at.mime = ocw_slice_str("text/plain"); at.size = 12;
    at.media_kind = OCW_MEDIA_SNIPPET; at.title = ocw_slice_str("Notes"); at.language = ocw_slice_str("");
    sc_feed_files_msg(s, 900, "", &at, 1);
    sc_step(s);
    uint64_t tag = oca_client_edit_snippet(s->cl, 1, 900, 41, "Notes v2", "c", "int main(void) { return 0; }");
    CHECK(tag != 0);
    char name[128], mime[64]; uint8_t *got = NULL; size_t len = 0;
    CHECK(sc_serve_upload(s, 42, 1024, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
    CHECK(len == strlen("int main(void) { return 0; }") && !strcmp(mime, "text/plain"));
    free(got);
    ocw_rbuf p; ocw_attach_media_set ms;
    CHECK(sc_read(s, OCW_MSG_ATTACH_MEDIA_SET, &p) && ocw_decode_attach_media_set(&p, &ms) == OCW_OK &&
          ms.attachment_id == 42 && ms.media_kind == OCW_MEDIA_SNIPPET);
    ocw_attach_media_ok mo = { 42 };
    FEED_STEP(s, ocw_encode_attach_media_ok, &mo);
    ocw_edit_snippet es;
    CHECK(sc_read(s, OCW_MSG_EDIT_SNIPPET, &p) && ocw_decode_edit_snippet(&p, &es) == OCW_OK &&
          es.message_id == 900 && es.attachment_id == 41 && es.new_attachment_id == 42);
    CHECK(sc_count(s, OCW_MSG_SEND) == 0);
    /* Told: the new one in the old one's place, edited. */
    ocw_snippet_edited se; memset(&se, 0, sizeof se);
    se.message_id = 900; se.channel_id = 1; se.attachment_id = 41;
    se.entry = at; se.entry.id = 42; se.entry.title = ocw_slice_str("Notes v2"); se.entry.language = ocw_slice_str("c");
    se.entry.edited_at_ms = 5000;
    FEED_STEP(s, ocw_encode_snippet_edited, &se);
    const oca_channel *c = oca_model_channel((oca_model *)m, 1);
    const oca_msg *msg = NULL;
    for (size_t i = 0; c && i < c->n_msgs; i++) if (c->msgs[i].message_id == 900) msg = &c->msgs[i];
    CHECK(msg && msg->n_attach == 1 && msg->attach[0].id == 42 && !strcmp(msg->attach[0].title, "Notes v2") &&
          !strcmp(msg->attach[0].language, "c") && msg->attach[0].edited_at == 5000);
    sc_stop(s);
}

/* Video messages (REQ-162/165): a post asked for while another transfer
 * runs waits its turn in the queue rather than being refused as busy -- the
 * poster up, then the video, then its media facts, then the message; the
 * message that comes back is described by its facts and its length; a video
 * past the 8 MiB inline ceiling is fetched whole into memory with its
 * progress, and its poster with it; and a post cancelled while it waits never
 * goes out. Small uploads; the fetched video is the one large transfer, in
 * memory. */
static void test_video_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    uint8_t earlier[1500];
    for (size_t k = 0; k < sizeof earlier; k++) earlier[k] = (uint8_t)(k * 3);
    const size_t VN = 3000, PN = 300;
    uint8_t *video = malloc(VN), *poster = malloc(PN), vcopy[3000], pcopy[300];
    CHECK(video && poster);
    if (!video || !poster) { free(video); free(poster); sc_stop(s); return; }
    for (size_t k = 0; k < VN; k++) video[k] = (uint8_t)(k * 13u + (k >> 8));
    for (size_t k = 0; k < PN; k++) poster[k] = (uint8_t)(k * 5u + 1u);
    memcpy(vcopy, video, VN); memcpy(pcopy, poster, PN);

    oca_client_fetch_attachment(s->cl, 55);
    uint64_t tag = oca_client_post_video(s->cl, 1, 0, video, VN, poster, PN, 65000, 1280, 720, "", 0);
    CHECK(tag != 0);                                    /* the core owns them now */
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_DOWNLOAD_BEGIN) == 1 && sc_count(s, OCW_MSG_UPLOAD_BEGIN) == 0);   /* its turn waits */
    CHECK(sc_serve_download(s, 55, earlier, sizeof earlier, 1000));
    size_t elen = 0;
    uint8_t *eb = take_fetched(s->cl, 55, &elen);
    CHECK(eb && elen == sizeof earlier && memcmp(eb, earlier, elen) == 0);
    free(eb);
    char name[128], mime[64]; uint8_t *got = NULL; size_t len = 0;
    CHECK(sc_serve_upload(s, 71, 1024, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
    CHECK(strcmp(mime, "image/jpeg") == 0 && len == PN && got && memcmp(got, pcopy, PN) == 0);
    CHECK(video_name_is(name, ".jpg"));
    free(got);
    CHECK(sc_serve_upload(s, 72, 1024, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
    CHECK(strcmp(mime, "video/mp4") == 0 && len == VN && got && memcmp(got, vcopy, VN) == 0);
    CHECK(video_name_is(name, ".mp4"));
    free(got);
    CHECK(sc_serve_video_post(s, 72, 71, 65000, 1280, 720, ""));
    sc_step(s);
    CHECK(m->media_posted_tag == tag);

    /* What comes back: a video, said as one with its length. */
    const size_t BIG = 9u * 1024u * 1024u, PB = 3000;
    ocw_attach_entry at; memset(&at, 0, sizeof at);
    at.id = 72; at.filename = ocw_slice_str("dana-video-20261202093000.mp4"); at.mime = ocw_slice_str("video/mp4");
    at.size = BIG; at.media_kind = OCW_MEDIA_VIDEO_MESSAGE; at.duration_ms = 65000; at.width = 1280; at.height = 720;
    at.poster_id = 71; at.title = at.language = ocw_slice_str("");
    sc_feed_files_msg(s, 120, "", &at, 1);
    sc_step(s);
    const oca_msg *vm = channel_video(m, 1);
    CHECK(vm != NULL);
    if (vm) {
        const oca_attachment *va = &vm->attach[0];
        CHECK(va->duration_ms == 65000 && va->width == 1280 && va->height == 720);
        CHECK(va->poster_id == 71 && va->size == BIG);
        CHECK(strcmp(va->mime, "video/mp4") == 0);
        char prev[96];
        oca_model_msg_preview(m, vm, prev, sizeof prev);
        CHECK(strstr(prev, "1:05") != NULL);   /* said as a video, with its length */
    }
    /* Fetched whole, past the inline ceiling, with its progress. */
    uint8_t *big = malloc(BIG), *pb = malloc(PB);
    CHECK(big && pb);
    if (big && pb) {
        for (size_t k = 0; k < BIG; k++) big[k] = (uint8_t)(k * 13u + (k >> 16));
        for (size_t k = 0; k < PB; k++) pb[k] = (uint8_t)(k * 5u + 1u);
        CHECK(oca_client_fetch_media(s->cl, 72) == 72);
        CHECK(sc_serve_download(s, 72, big, BIG, OCW_ATTACH_CHUNK_SIZE));
        size_t vlen = 0;
        uint8_t *vb = take_fetched(s->cl, 72, &vlen);
        CHECK(vb && vlen == BIG && memcmp(vb, big, BIG) == 0);
        free(vb);
        CHECK(m->xfer_tag == 72 && m->xfer_done == BIG && m->xfer_total == BIG);
        oca_client_fetch_attachment(s->cl, 71);
        CHECK(sc_serve_download(s, 71, pb, PB, 1000));
        size_t plen = 0;
        uint8_t *pbytes = take_fetched(s->cl, 71, &plen);
        CHECK(pbytes && plen == PB && memcmp(pbytes, pb, PB) == 0);
        free(pbytes);
    }
    free(big); free(pb);

    /* Cancelled while queued behind another post: only the other goes out. */
    uint8_t *v2 = malloc(2000), *p2 = malloc(100), *v3 = malloc(1000), *p3 = malloc(100);
    if (v2 && p2 && v3 && p3) {
        memset(v2, 2, 2000); memset(p2, 2, 100); memset(v3, 3, 1000); memset(p3, 3, 100);
        uint64_t t2 = oca_client_post_video(s->cl, 1, 0, v2, 2000, p2, 100, 1000, 640, 360, "first", 0);
        uint64_t t3 = oca_client_post_video(s->cl, 1, 0, v3, 1000, p3, 100, 1000, 640, 360, "second", 0);
        oca_client_cancel_transfer(s->cl, t2);
        CHECK(sc_serve_upload(s, 81, 1024, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
        CHECK(len == 100 && got && got[0] == 3);       /* the second's poster first */
        free(got);
        CHECK(sc_serve_upload(s, 82, 1024, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
        CHECK(len == 1000 && got && got[0] == 3);
        free(got);
        CHECK(sc_serve_video_post(s, 82, 81, 1000, 640, 360, "second"));
        sc_step(s);
        CHECK(m->media_posted_tag == t3);
        CHECK(sc_count(s, OCW_MSG_UPLOAD_BEGIN) == 0 && sc_count(s, OCW_MSG_SEND) == 0);   /* nothing of the first */
    } else {
        free(v2); free(p2); free(v3); free(p3);
    }
    sc_stop(s);
}

/* Several files and a line of text as ONE message (REQ-140): the files go
 * up in order and one SEND carries them all, in that order, with the text, its
 * outcome readable by tag; the same into a thread is a reply; a file that
 * cannot be read posts nothing; no more than the wire carries, and nothing
 * empty; and bytes held in memory beside a file on disk go up under the name
 * given -- copied, so the caller's buffer may go at once. */
/* The daily recap (REQ-310): RECAP kept in the model; a channel toggled in and
 * out sends the whole recap with this machine's offset; one told with another
 * offset is sent back with this one's. */
static ocw_result enc_recap(ocw_wbuf *w, uint16_t v, const ocw_recap *m) { return ocw_encode_recap(w, v, OCW_MSG_RECAP, m); }
static void test_recap_core(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    CHECK(m->recap_time == OCW_RECAP_DEFAULT_TIME && m->recap_days == OCW_RECAP_DEFAULT_DAYS && m->recap_n == 0);
    int off = ocs_utc_offset_min();
    ocw_recap rc; memset(&rc, 0, sizeof rc);
    rc.time_min = 420; rc.days = 0x02; rc.tz_offset_min = (int16_t)off; rc.count = 1; rc.channels[0] = 30;
    FEED_STEP(s, enc_recap, &rc);
    CHECK(m->recap_known && m->recap_time == 420 && m->recap_days == 0x02 && oca_model_recap_has(m, 30) && !oca_model_recap_has(m, 31));
    CHECK(sc_count(s, OCW_MSG_RECAP_SET) == 0);            /* its offset is this machine's: nothing sent */
    CHECK(oca_client_recap_toggle(s->cl, 31) == 1);
    sc_step(s);
    ocw_rbuf p; ocw_recap out;
    CHECK(sc_read(s, OCW_MSG_RECAP_SET, &p) && ocw_decode_recap(&p, &out) == OCW_OK && out.count == 2 &&
          out.channels[0] == 30 && out.channels[1] == 31 && out.time_min == 420 && out.days == 0x02 && out.tz_offset_min == off);
    CHECK(oca_client_recap_toggle(s->cl, 30) == 0);        /* taken out, the rest kept */
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_RECAP_SET, &p) && ocw_decode_recap(&p, &out) == OCW_OK && out.count == 0);
    /* Told with an offset that is not this machine's: sent back with it. */
    rc.tz_offset_min = (int16_t)(off + 60);
    FEED_STEP(s, enc_recap, &rc);
    CHECK(sc_read(s, OCW_MSG_RECAP_SET, &p) && ocw_decode_recap(&p, &out) == OCW_OK && out.tz_offset_min == off && out.count == 1);
    sc_stop(s);
}

/* To-do (REQ-231): TODO_ITEM adds, replaces and removes the model's tasks; a
 * saved item checked off on another device shows as done; a to-do's reminder
 * come due is told once with its text; the calls' frames. */
static void test_tasks_model(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_todo_item ti = { 7, ocw_slice_str("Send the report"), 1000, 0, 0, 5, 0 };
    FEED_STEP(s, ocw_encode_todo_item, &ti);
    ti.id = 8; ti.text = ocw_slice_str("Book the room");
    FEED_STEP(s, ocw_encode_todo_item, &ti);
    CHECK(m->n_tasks == 2 && m->tasks[0].id == 7 && !strcmp(m->tasks[0].text, "Send the report") && m->tasks[0].due_at == 1000);
    ti.id = 7; ti.text = ocw_slice_str("Send the Q3 report"); ti.done_at_ms = 2000;      /* edited and done elsewhere */
    FEED_STEP(s, ocw_encode_todo_item, &ti);
    CHECK(m->n_tasks == 2 && !strcmp(m->tasks[0].text, "Send the Q3 report") && m->tasks[0].done_at == 2000);
    ti.id = 8; ti.deleted = 1;
    FEED_STEP(s, ocw_encode_todo_item, &ti);
    CHECK(m->n_tasks == 1 && m->tasks[0].id == 7);
    /* A reminder on one, come due: told with its text. */
    uint32_t seq = m->reminder_seq;
    ocw_activity_entry ae = { OCW_ACT_TODO, 7, 0, 0, 3000, ocw_slice_str("Send the Q3 report"), 0 };
    FEED_STEP(s, ocw_encode_activity_entry, &ae);
    CHECK(m->reminder_seq == seq + 1 && m->reminder_todo == 7 && m->reminder_mid == 0 &&
          !strcmp(m->reminder_todo_text, "Send the Q3 report"));
    /* The calls: add, done, a saved message checked off. */
    oca_client_set_todo(s->cl, OCW_TODO_ADD, 0, "Call the plumber", 4000, 3500);
    oca_client_set_todo(s->cl, OCW_TODO_DONE, 7, NULL, 0, 0);
    oca_client_saved_done(s->cl, 900, 1);
    sc_step(s);
    ocw_rbuf p; ocw_set_todo st; ocw_save_item si;
    CHECK(sc_read(s, OCW_MSG_SET_TODO, &p) && ocw_decode_set_todo(&p, &st) == OCW_OK && st.op == OCW_TODO_ADD &&
          st.id == 0 && slice_is(st.text, "Call the plumber") && st.due_ms == 4000 && st.remind_at_ms == 3500);
    CHECK(sc_read(s, OCW_MSG_SET_TODO, &p) && ocw_decode_set_todo(&p, &st) == OCW_OK && st.op == OCW_TODO_DONE && st.id == 7);
    CHECK(sc_read(s, OCW_MSG_SAVE_ITEM, &p) && ocw_decode_save_item(&p, &si) == OCW_OK && si.message_id == 900 && si.op == OCW_SAVE_DONE);
    /* A listing starts afresh: the tasks go, and come back with it. */
    oca_client_list_saved(s->cl);
    CHECK(m->n_tasks == 0);
    sc_stop(s);
}

/* HEAVY_QUEUED and USAGE's heavy work: a waiting render or export is kept on
 * the model, its sequence moving each time; USAGE's budget, what is held and
 * what waits per stream reach the Usage tab's view. */
static void test_heavy_queued_model(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    uint32_t seq0 = m->heavy_queued_seq;
    ocw_heavy_queued hq = { OCW_HEAVY_KIND_TTS, 4242 };
    FEED_STEP(s, ocw_encode_heavy_queued, &hq);
    CHECK(m->heavy_queued_seq == seq0 + 1 && m->heavy_queued_kind == OCW_HEAVY_KIND_TTS && m->heavy_queued_id == 4242);
    hq.kind = OCW_HEAVY_KIND_EXPORT; hq.id = 77;
    FEED_STEP(s, ocw_encode_heavy_queued, &hq);
    CHECK(m->heavy_queued_seq == seq0 + 2 && m->heavy_queued_kind == OCW_HEAVY_KIND_EXPORT && m->heavy_queued_id == 77);
    ocw_usage us; memset(&us, 0, sizeof us);
    us.days = 7; us.heavy_budget_mb = 4096; us.heavy_held_mb = 170;
    us.heavy_waiting[1] = 2; us.heavy_waiting[4] = 1;
    FEED_STEP(s, ocw_encode_usage, &us);
    CHECK(m->usage_have && m->usage.heavy_budget_mb == 4096 && m->usage.heavy_held_mb == 170 &&
          m->usage.heavy_waiting[1] == 2 && m->usage.heavy_waiting[4] == 1 && m->usage.heavy_waiting[2] == 0);
    sc_stop(s);
}

/* A DM's conversion: the proposal kept on the conversation as DM_CONVERSION
 * says, cleared when it says none; the three calls' frames. */
static void test_dm_conversion_model(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    sc_feed_channel(s, 30, "", OCW_CHANNEL_KIND_DM, ERIK);
    sc_step(s);
    static ocw_dm_conversion dc;
    memset(&dc, 0, sizeof dc);
    dc.channel_id = 30; dc.proposed_by = ERIK; dc.name = ocw_slice_str("design-crew"); dc.count = 1; dc.agreed[0] = ERIK;
    FEED_STEP(s, ocw_encode_dm_conversion, &dc);
    const oca_channel *c = oca_model_channel((oca_model *)m, 30);
    CHECK(c && c->dmc_proposer == ERIK && !strcmp(c->dmc_name, "design-crew") && c->dmc_n == 1);
    CHECK(oca_model_dmconv_agreed(m, 30, ERIK) && !oca_model_dmconv_agreed(m, 30, DANA));
    /* The calls: agree, decline, withdraw, propose. */
    oca_client_dmconv_answer(s->cl, 30, 1);
    oca_client_dmconv_answer(s->cl, 30, 0);
    oca_client_dmconv_withdraw(s->cl, 30);
    oca_client_dmconv_propose(s->cl, 30, "crew");
    sc_step(s);
    ocw_rbuf p; ocw_answer_dm_conversion an; uint64_t cid = 0; ocw_propose_dm_conversion pr;
    CHECK(sc_read(s, OCW_MSG_ANSWER_DM_CONVERSION, &p) && ocw_decode_answer_dm_conversion(&p, &an) == OCW_OK && an.agree == 1);
    CHECK(sc_read(s, OCW_MSG_ANSWER_DM_CONVERSION, &p) && ocw_decode_answer_dm_conversion(&p, &an) == OCW_OK && an.agree == 0);
    CHECK(sc_read(s, OCW_MSG_WITHDRAW_DM_CONVERSION, &p) && ocw_decode_withdraw_dm_conversion(&p, &cid) == OCW_OK && cid == 30);
    CHECK(sc_read(s, OCW_MSG_PROPOSE_DM_CONVERSION, &p) && ocw_decode_propose_dm_conversion(&p, &pr) == OCW_OK &&
          slice_is(pr.name, "crew"));
    /* None waiting now. */
    memset(&dc, 0, sizeof dc);
    dc.channel_id = 30; dc.name = ocw_slice_str("");
    FEED_STEP(s, ocw_encode_dm_conversion, &dc);
    c = oca_model_channel((oca_model *)m, 30);
    CHECK(c && c->dmc_proposer == 0 && !oca_model_dmconv_agreed(m, 30, ERIK));
    sc_stop(s);
}

/* May I post here: everywhere, but in a channel kept to its managers and
 * admins, where a member may not unless a manager of it; an owner may. */
static void test_may_post(void) {
    for (int as_owner = 0; as_owner < 2; as_owner++) {
        stc *s = as_owner ? sc_start() : sc_start_as(ERIK, OCW_ROLE_MEMBER, NULL, NULL);
        if (!s) return;
        sc_drop(s);
        const oca_model *m = sc_model(s);
        static ocw_channel_info ci;
        memset(&ci, 0, sizeof ci);
        ci.channel_id = 60; ci.kind = OCW_CHANNEL_KIND; ci.name = ocw_slice_str("announcements");
        ci.is_public = 1; ci.joined = 1; ci.topic = ocw_slice_str("");
        FEED_STEP(s, ocw_encode_channel_info, &ci);
        CHECK(oca_model_may_post(m, 60));                         /* everyone, to start */
        ci.post_policy = OCW_POST_MANAGERS;
        FEED_STEP(s, ocw_encode_channel_info, &ci);
        CHECK(oca_model_may_post(m, 60) == as_owner);             /* the owner may; a member not */
        CHECK(oca_model_may_post(m, 1));                          /* elsewhere, as before */
        if (!as_owner) {                                          /* made its manager: may */
            ci.n_managers = 1; ci.managers[0] = ERIK;
            FEED_STEP(s, ocw_encode_channel_info, &ci);
            CHECK(oca_model_may_post(m, 60));
        }
        sc_stop(s);
    }
}

/* A bulk action: one per-member frame at a time, the next once the last is
 * answered; changed and refused counted, the first reason kept. */
static void test_admin_bulk(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    uint64_t ids[3] = { ERIK, FAYE, DANA };
    oca_client_admin_bulk(s->cl, OCA_BULK_ROLE, OCW_ROLE_ADMIN, ids, 3);
    sc_step(s);
    ocw_rbuf p; ocw_set_role sr;
    CHECK(sc_read(s, OCW_MSG_SET_ROLE, &p) && ocw_decode_set_role(&p, &sr) == OCW_OK && sr.user_id == ERIK && sr.role == OCW_ROLE_ADMIN);
    oca_client_admin_bulk_step(s->cl);                   /* not answered yet: nothing more */
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_SET_ROLE) == 0);                 /* the first was read: no second yet */
    { ocw_user_updated u = { ERIK, OCW_ROLE_ADMIN, 0 }; FEED_STEP(s, ocw_encode_user_updated, &u); }
    CHECK(m->bulk.ok == 1 && !m->bulk.awaiting);
    sc_drop(s);
    oca_client_admin_bulk_step(s->cl);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SET_ROLE, &p) && ocw_decode_set_role(&p, &sr) == OCW_OK && sr.user_id == FAYE);
    { ocw_error e = { OCW_ERR_FORBIDDEN, 0, { NULL, 0 }, ocw_slice_str("not allowed") }; FEED_STEP(s, ocw_encode_error, &e); }
    CHECK(m->bulk.failed == 1 && m->bulk.first_reason[0]);
    sc_drop(s);
    oca_client_admin_bulk_step(s->cl);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SET_ROLE, &p) && ocw_decode_set_role(&p, &sr) == OCW_OK && sr.user_id == DANA);
    { ocw_user_updated u = { DANA, OCW_ROLE_ADMIN, 0 }; FEED_STEP(s, ocw_encode_user_updated, &u); }
    oca_client_admin_bulk_step(s->cl);
    CHECK(m->bulk.ok == 2 && m->bulk.failed == 1 && !m->bulk.running);
    sc_stop(s);
}

/* Search's other kinds: files by name into a list of their own, beside the
 * Files view's, even with both in flight or one refused; channels and people
 * matched from what the client holds, never one it may not see. */
static void test_search_kinds(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p; ocw_list_files lf;
    /* Both asked; the replies, in order, go each to their own list. */
    oca_client_list_files(s->cl, 1);
    oca_client_search_files(s->cl, "Rep");
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_LIST_FILES, &p) && ocw_decode_list_files(&p, &lf) == OCW_OK && lf.channel_id == 1 && lf.name.len == 0);
    CHECK(sc_read(s, OCW_MSG_LIST_FILES, &p) && ocw_decode_list_files(&p, &lf) == OCW_OK && lf.channel_id == 0 && slice_is(lf.name, "Rep"));
    sc_feed_file(s, 1, 1000);
    { ocw_files f = { 1, 1, 0 }; FEED(s, ocw_encode_files, &f); }
    sc_feed_file(s, 2, 2000);
    { ocw_files f = { 0, 1, 1 }; FEED(s, ocw_encode_files, &f); }
    sc_step(s);
    CHECK(m->n_files == 1 && m->files[0].id == 1);
    CHECK(m->n_sfiles == 1 && m->sfiles[0].id == 2 && !m->sfiles_loading && m->sfiles_more);
    /* A list refused (a bare error, no end): the next search still lands right. */
    sc_drop(s);
    oca_client_list_files(s->cl, 99);
    oca_client_search_files(s->cl, "page");
    sc_step(s);
    sc_feed_file(s, 3, 3000);
    { ocw_files f = { 0, 1, 0 }; FEED(s, ocw_encode_files, &f); }
    sc_step(s);
    CHECK(m->n_sfiles == 1 && m->sfiles[0].id == 3 && !m->sfiles_more && !strcmp(m->sfiles[0].filename, "page.bin"));
    /* Channels: by name or topic, joined or public; never a private one not joined. */
    {
        static ocw_channel_list_entry e[3];
        memset(e, 0, sizeof e);
        const char *nm[3] = { "launch-day", "random", "ops-private" };
        const char *tp[3] = { "", "Friday release talk", "" };
        for (int i = 0; i < 3; i++) {
            e[i].channel_id = 40 + (uint64_t)i; e[i].name = ocw_slice_str(nm[i]); e[i].kind = OCW_CHANNEL_KIND;
            e[i].topic = ocw_slice_str(tp[i]); e[i].preview = ocw_slice_str("");
        }
        e[0].is_public = 1; e[0].joined = 0;      /* public, not joined: may join */
        e[1].is_public = 1; e[1].joined = 1;
        e[2].is_public = 0; e[2].joined = 0;      /* private, not in it */
        e[1].member_count = 17;
        ocw_channel_list l = { 3, e };
        FEED_STEP(s, ocw_encode_channel_list, &l);
    }
    {   /* Each channel's member count, from the list (protocol 92). */
        const oca_channel *rc = oca_model_channel((oca_model *)m, 41);
        CHECK(rc && rc->member_count == 17);
    }
    size_t ix[8];
    size_t n = oca_model_search_channels(m, "LAUNCH", ix, 8);
    CHECK(n == 1 && m->channels[ix[0]].channel_id == 40);
    n = oca_model_search_channels(m, "friday", ix, 8);
    CHECK(n == 1 && m->channels[ix[0]].channel_id == 41);
    CHECK(oca_model_search_channels(m, "ops", ix, 8) == 0);
    /* People: by name. */
    n = oca_model_search_people(m, "ERI", ix, 8);
    CHECK(n == 1 && m->users[ix[0]].user_id == ERIK);
    CHECK(oca_model_search_people(m, "", ix, 8) == 0);
    sc_stop(s);
}

/* An image's description: declared with its upload (a file that is not an
 * image declares none), carried on the message as it comes back, changed by
 * SET_ALT_TEXT, and updated in the model by ALT_TEXT. */
static void test_alt_text_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    const char *txt = tpath("core_alt.txt");
    CHECK(write_file(txt, (const uint8_t *)"notes", 5) == 0);
    uint8_t img[200];
    for (size_t i = 0; i < sizeof img; i++) img[i] = (uint8_t)i;
    oca_post_item items[2];
    memset(items, 0, sizeof items);
    items[0].data = img; items[0].len = sizeof img; items[0].name = "cat.png"; items[0].alt = "A cat asleep";
    items[1].path = txt; items[1].alt = "Not an image";
    CHECK(oca_client_post_items(s->cl, 1, 0, items, 2, "", 0) != 0);
    char name[128], mime[64]; uint8_t *got = NULL; size_t len = 0;
    CHECK(sc_serve_upload(s, 301, 1000, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
    CHECK(strcmp(name, "cat.png") == 0 && strcmp(g_sc_upload_alt, "A cat asleep") == 0);
    free(got); got = NULL;
    CHECK(sc_serve_upload(s, 302, 1000, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
    CHECK(strcmp(name, "core_alt.txt") == 0 && g_sc_upload_alt[0] == '\0');
    free(got);
    ocw_attach_entry at[2];
    memset(at, 0, sizeof at);
    at[0].id = 301; at[0].filename = ocw_slice_str("cat.png"); at[0].mime = ocw_slice_str("image/png");
    at[0].size = sizeof img; at[0].alt = ocw_slice_str("A cat asleep");
    at[1].id = 302; at[1].filename = ocw_slice_str("core_alt.txt"); at[1].mime = ocw_slice_str("text/plain");
    at[1].size = 5;
    for (int k = 0; k < 2; k++) { at[k].title = at[k].language = ocw_slice_str(""); if (k) at[k].alt = ocw_slice_str(""); }
    sc_feed_files_msg(s, 140, "", at, 2);
    sc_step(s);
    const oca_msg *pm = NULL;
    const oca_channel *ch = oca_model_channel((oca_model *)m, 1);
    for (size_t i = 0; ch && i < ch->n_msgs; i++) if (ch->msgs[i].message_id == 140) pm = &ch->msgs[i];
    CHECK(pm && pm->n_attach == 2);
    if (pm && pm->n_attach == 2)
        CHECK(strcmp(pm->attach[0].alt, "A cat asleep") == 0 && pm->attach[1].alt[0] == '\0');
    /* Changed: the frame sent, and the change as the daemon tells it. */
    oca_client_set_alt_text(s->cl, 301, "A grey cat asleep");
    sc_step(s);
    ocw_rbuf p; ocw_set_alt_text sa;
    CHECK(sc_read(s, OCW_MSG_SET_ALT_TEXT, &p) && ocw_decode_set_alt_text(&p, &sa) == OCW_OK &&
          sa.attachment_id == 301 && slice_is(sa.alt, "A grey cat asleep"));
    ocw_alt_text ta = { 1, 140, 301, ocw_slice_str("A grey cat asleep") };
    FEED_STEP(s, ocw_encode_alt_text, &ta);
    if (pm) CHECK(strcmp(pm->attach[0].alt, "A grey cat asleep") == 0);
    unlink(txt);
    sc_stop(s);
}

/* A channel made with its topic and a description longer than a small frame. */
static void test_create_channel_frame(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    char descr[OCW_MAX_DESCRIPTION + 1];
    memset(descr, 'd', OCW_MAX_DESCRIPTION); descr[OCW_MAX_DESCRIPTION] = '\0';
    oca_client_create_channel_with(s->cl, "launch", 0, "Ship on Friday", descr);
    sc_step(s);
    ocw_rbuf p; ocw_create_channel cc;
    CHECK(sc_read(s, OCW_MSG_CREATE_CHANNEL, &p) && ocw_decode_create_channel(&p, &cc) == OCW_OK &&
          slice_is(cc.name, "launch") && cc.is_public == 0 && slice_is(cc.topic, "Ship on Friday") &&
          cc.description.len == OCW_MAX_DESCRIPTION);
    sc_stop(s);
}

/* A channel's feeds (REQ-403): each list replaces the one before; asking,
 * adding and removing go as their frames. */
static void test_channel_feeds_model(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_channel_feed_entry e[2] = {
        { 3, ocw_slice_str("https://a.example.test/rss"), ocw_slice_str("A news"), 11, 0, 1751200500000ull },
        { 4, ocw_slice_str("https://b.example.test/atom"), ocw_slice_str(""), 12, 1, 0 },
    };
    ocw_channel_feeds cf = { 1, 2, e };
    FEED_STEP(s, ocw_encode_channel_feeds, &cf);
    const oca_channel *ch = oca_model_channel((oca_model *)m, 1);
    CHECK(ch && ch->feeds_known && ch->n_feeds == 2 && ch->feeds[0].id == 3 && !strcmp(ch->feeds[0].title, "A news") &&
          !strcmp(ch->feeds[1].url, "https://b.example.test/atom") && ch->feeds[1].paused == 1 && ch->feeds[1].added_by == 12 &&
          ch->feeds[0].last_ok_ms == 1751200500000ull);
    cf.n = 1; cf.entries = &e[1];
    FEED_STEP(s, ocw_encode_channel_feeds, &cf);
    ch = oca_model_channel((oca_model *)m, 1);
    CHECK(ch && ch->n_feeds == 1 && ch->feeds[0].id == 4);
    cf.n = 0;
    FEED_STEP(s, ocw_encode_channel_feeds, &cf);
    ch = oca_model_channel((oca_model *)m, 1);
    CHECK(ch && ch->n_feeds == 0 && ch->feeds_known);
    sc_drop(s);
    oca_client_list_channel_feeds(s->cl, 1);
    oca_client_add_channel_feed(s->cl, 1, "https://c.example.test/feed");
    oca_client_remove_channel_feed(s->cl, 1, 4);
    sc_step(s);
    ocw_rbuf p;
    ocw_list_channel_feeds lf; ocw_set_channel_feed sf;
    CHECK(sc_read(s, OCW_MSG_LIST_CHANNEL_FEEDS, &p) && ocw_decode_list_channel_feeds(&p, &lf) == OCW_OK && lf.channel_id == 1);
    CHECK(sc_read(s, OCW_MSG_SET_CHANNEL_FEED, &p) && ocw_decode_set_channel_feed(&p, &sf) == OCW_OK && sf.op == OCW_FEED_ADD &&
          sf.channel_id == 1 && slice_is(sf.url, "https://c.example.test/feed"));
    CHECK(sc_read(s, OCW_MSG_SET_CHANNEL_FEED, &p) && ocw_decode_set_channel_feed(&p, &sf) == OCW_OK && sf.op == OCW_FEED_REMOVE &&
          sf.channel_id == 1 && sf.feed_id == 4);
    sc_stop(s);
}

/* The sidebar's suggestions: asked for, and held as the daemon answered; the
 * next answer takes the whole place of it. */
static void test_suggestions_model(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    CHECK(!m->suggest_known);
    oca_client_sidebar_suggestions(s->cl);
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_GET_SIDEBAR_SUGGESTIONS) == 1);
    static ocw_sidebar_suggestions sg = { 1, { { OCW_SUGGEST_ANNOUNCEMENTS, 2, { 5, 9 } } } }, none;
    FEED_STEP(s, ocw_encode_sidebar_suggestions, &sg);
    CHECK(m->suggest_known && m->suggest.n == 1 && m->suggest.items[0].kind == OCW_SUGGEST_ANNOUNCEMENTS && m->suggest.items[0].ids[1] == 9);
    FEED_STEP(s, ocw_encode_sidebar_suggestions, &none);
    CHECK(m->suggest_known && m->suggest.n == 0);
    sc_stop(s);
}

/* Who can see a file (REQ-143): asked as its frame; the answer kept in the model. */
static void test_file_access_model(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    oca_client_file_access(s->cl, 41);
    sc_step(s);
    ocw_rbuf p;
    ocw_file_access fa;
    CHECK(sc_read(s, OCW_MSG_FILE_ACCESS, &p) && ocw_decode_file_access(&p, &fa) == OCW_OK && fa.attachment_id == 41);
    ocw_file_access_info fi = { 41, 7, OCW_CHANNEL_KIND, ocw_slice_str("design"), 12 };
    FEED_STEP(s, ocw_encode_file_access_info, &fi);
    CHECK(m->file_access_id == 41 && m->file_access_channel == 7 && m->file_access_kind == OCW_CHANNEL_KIND &&
          !strcmp(m->file_access_name, "design") && m->file_access_members == 12);
    ocw_file_access_info dm = { 42, 9, OCW_CHANNEL_KIND_DM, ocw_slice_str(""), 2 };
    FEED_STEP(s, ocw_encode_file_access_info, &dm);
    CHECK(m->file_access_id == 42 && m->file_access_kind == OCW_CHANNEL_KIND_DM && !m->file_access_name[0] &&
          m->file_access_members == 2);
    sc_stop(s);
}

/* The directory's filters and sorts, over a model of five people, five
 * channels and three groups: each filter keeps only what it says, each sort
 * orders as it says, and a DM, an agent and a call's chat are never listed. */
static void test_directory_filters(void) {
    static oca_model m;
    memset(&m, 0, sizeof m);
    static oca_member users[6];
    memset(users, 0, sizeof users);
    struct { uint64_t id; const char *name, *title, *tz; uint8_t role, disabled, agent; uint64_t seen; } U[6] = {
        { 1, "Ada",   "Engineer",        "Europe/London", OCW_ROLE_OWNER,  0, 0, 500 },
        { 2, "bea",   "Senior engineer", "America/Denver", OCW_ROLE_MEMBER, 0, 0, 900 },
        { 3, "Cal",   "Designer",        "Europe/London", OCW_ROLE_ADMIN,  0, 0, 100 },
        { 4, "Dee",   "Engineer",        "Asia/Tokyo",    OCW_ROLE_MEMBER, 1, 0, 700 },
        { 5, "Eve",   "",                "",              OCW_ROLE_MEMBER, 0, 0, 0 },
        { 6, "Robot", "Engineer",        "Europe/London", OCW_ROLE_MEMBER, 0, 1, 999 },
    };
    for (int i = 0; i < 6; i++) {
        users[i].user_id = U[i].id; users[i].role = U[i].role; users[i].disabled = U[i].disabled; users[i].agent = U[i].agent;
        users[i].last_seen = U[i].seen;
        snprintf(users[i].name, sizeof users[i].name, "%s", U[i].name);
        snprintf(users[i].title, sizeof users[i].title, "%s", U[i].title);
        snprintf(users[i].timezone, sizeof users[i].timezone, "%s", U[i].tz);
    }
    m.users = users; m.n_users = 6;
    static oca_channel ch[7];
    memset(ch, 0, sizeof ch);
    struct { uint64_t id; const char *name; uint8_t kind, pub, joined, archived; uint32_t members; uint64_t last; uint64_t call; } C[7] = {
        { 10, "general",  OCW_CHANNEL_KIND, 1, 1, 0, 40, 300, 0 },
        { 11, "design",   OCW_CHANNEL_KIND, 1, 0, 0, 12, 900, 0 },
        { 12, "secret",   OCW_CHANNEL_KIND, 0, 1, 0, 3,  500, 0 },
        { 13, "old-news", OCW_CHANNEL_KIND, 1, 1, 1, 25, 100, 0 },
        { 14, "Budget",   OCW_CHANNEL_KIND, 0, 1, 0, 8,  800, 0 },
        { 15, "ada-bea",  OCW_CHANNEL_KIND_DM, 0, 1, 0, 2, 999, 0 },
        { 16, "call-chat", OCW_CHANNEL_KIND, 0, 1, 0, 4, 999, 77 },
    };
    for (int i = 0; i < 7; i++) {
        ch[i].channel_id = C[i].id; ch[i].name = (char *)C[i].name; ch[i].kind = C[i].kind; ch[i].is_public = C[i].pub;
        ch[i].joined = C[i].joined; ch[i].archived = C[i].archived; ch[i].member_count = C[i].members;
        ch[i].last_message_at = C[i].last; ch[i].call_id = C[i].call;
    }
    m.channels = ch; m.n_channels = 7;
    static oca_group_view g[3];
    memset(g, 0, sizeof g);
    static oca_group_view *gp[3];
    const char *gn[3] = { "Platform", "design-team", "Ops" };
    uint16_t gs[3] = { 4, 9, 4 };
    for (int i = 0; i < 3; i++) {
        g[i].id = (uint64_t)(20 + i); g[i].n_members = gs[i];
        snprintf(g[i].name, sizeof g[i].name, "%s", gn[i]);
        snprintf(g[i].handle, sizeof g[i].handle, "%s", gn[i]);
        gp[i] = &g[i];
    }
    m.groups = gp; m.n_groups = 3;

    size_t ix[8]; uint64_t ids[8];
    /* People: by name, the agent left out. */
    oca_dir_people p = { -1, OCA_DIR_ANY_STATE, NULL, NULL, NULL, OCA_DIR_BY_NAME };
    size_t n = oca_dir_filter_people(&m, &p, ix, 8);
    CHECK(n == 5 && ix[0] == 0 && ix[1] == 1 && ix[2] == 2 && ix[3] == 3 && ix[4] == 4);
    /* By role; by state; by title; by time zone; by name. */
    p.role = OCW_ROLE_MEMBER;
    n = oca_dir_filter_people(&m, &p, ix, 8);
    CHECK(n == 3 && ix[0] == 1 && ix[1] == 3 && ix[2] == 4);
    p.role = -1; p.state = OCA_DIR_DEACTIVATED;
    n = oca_dir_filter_people(&m, &p, ix, 8);
    CHECK(n == 1 && ix[0] == 3);
    p.state = OCA_DIR_ACTIVE; p.title = "engineer";
    n = oca_dir_filter_people(&m, &p, ix, 8);
    CHECK(n == 2 && ix[0] == 0 && ix[1] == 1);
    p.title = NULL; p.tz = "Europe/London";
    n = oca_dir_filter_people(&m, &p, ix, 8);
    CHECK(n == 2 && ix[0] == 0 && ix[1] == 2);
    p.tz = NULL; p.q = "ev";
    n = oca_dir_filter_people(&m, &p, ix, 8);
    CHECK(n == 1 && ix[0] == 4);                 /* Eve */
    /* What is typed finds a title and a status too. */
    p.q = "ENGINEER";
    n = oca_dir_filter_people(&m, &p, ix, 8);
    CHECK(n == 2 && ix[0] == 0 && ix[1] == 1);   /* Ada and bea; Dee is deactivated */
    snprintf(users[4].status_text, sizeof users[4].status_text, "At lunch");
    p.q = "lunch";
    n = oca_dir_filter_people(&m, &p, ix, 8);
    CHECK(n == 1 && ix[0] == 4);
    /* Recently active first. */
    p.q = NULL; p.state = OCA_DIR_ANY_STATE; p.sort = OCA_DIR_BY_ACTIVE;
    n = oca_dir_filter_people(&m, &p, ix, 8);
    CHECK(n == 5 && ix[0] == 1 && ix[1] == 3 && ix[2] == 0 && ix[3] == 2 && ix[4] == 4);

    /* Channels: by name, never a DM or a call's chat; archived left out by default. */
    oca_dir_channels c = { OCA_DIR_ANY, OCA_DIR_ANY, OCA_DIR_LIVE, NULL, OCA_DIR_BY_NAME };
    n = oca_dir_filter_channels(&m, &c, ids, 8);
    CHECK(n == 4 && ids[0] == 14 && ids[1] == 11 && ids[2] == 10 && ids[3] == 12);
    /* Private ones you are in, by members. */
    c.vis = OCA_DIR_PRIVATE; c.sort = OCA_DIR_BY_MEMBERS;
    n = oca_dir_filter_channels(&m, &c, ids, 8);
    CHECK(n == 2 && ids[0] == 14 && ids[1] == 12);
    /* Public, not a member. */
    c.vis = OCA_DIR_PUBLIC; c.member = OCA_DIR_NOT_MEMBER; c.sort = OCA_DIR_BY_NAME;
    n = oca_dir_filter_channels(&m, &c, ids, 8);
    CHECK(n == 1 && ids[0] == 11);
    /* Archived only; either, by latest activity. */
    c.vis = OCA_DIR_ANY; c.member = OCA_DIR_ANY; c.archived = OCA_DIR_ARCHIVED;
    n = oca_dir_filter_channels(&m, &c, ids, 8);
    CHECK(n == 1 && ids[0] == 13);
    c.archived = OCA_DIR_EITHER; c.sort = OCA_DIR_BY_ACTIVE;
    n = oca_dir_filter_channels(&m, &c, ids, 8);
    CHECK(n == 5 && ids[0] == 11 && ids[1] == 14 && ids[2] == 12 && ids[3] == 10 && ids[4] == 13);
    c.sort = OCA_DIR_BY_MEMBERS; c.q = "e";
    n = oca_dir_filter_channels(&m, &c, ids, 8);
    CHECK(n == 5 && ids[0] == 10 && ids[1] == 13 && ids[2] == 11 && ids[3] == 14 && ids[4] == 12);

    /* Groups: by name; by size, the largest first; by a part of the name. */
    n = oca_dir_filter_groups(&m, NULL, OCA_DIR_BY_NAME, ix, 8);
    CHECK(n == 3 && ix[0] == 1 && ix[1] == 2 && ix[2] == 0);
    n = oca_dir_filter_groups(&m, NULL, OCA_DIR_BY_MEMBERS, ix, 8);
    CHECK(n == 3 && ix[0] == 1 && ix[1] == 2 && ix[2] == 0);
    n = oca_dir_filter_groups(&m, "PLAT", OCA_DIR_BY_NAME, ix, 8);
    CHECK(n == 1 && ix[0] == 0);
}

/* Someone this person invited has joined (protocol 93): the model keeps who,
 * and counts each, for the frontend's one "say hello" each. */
static void test_invitee_joined_model(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    uint32_t seq0 = m->invitee_joined_seq;
    ocw_invitee_joined ij = { 77 };
    FEED_STEP(s, ocw_encode_invitee_joined, &ij);
    CHECK(m->invitee_joined_user == 77 && m->invitee_joined_seq == seq0 + 1);
    ij.user_id = 78;
    FEED_STEP(s, ocw_encode_invitee_joined, &ij);
    CHECK(m->invitee_joined_user == 78 && m->invitee_joined_seq == seq0 + 2);
    sc_stop(s);
}

/* People added to a DM: the frame asked for, the conversation grown in place by
 * the CHANNEL_INFO that answers it, and the refusal that those people have one
 * already, which names it and changes nothing. */
static void test_add_to_dm(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p; ocw_add_to_dm ad;
    ocw_channel_info ci; memset(&ci, 0, sizeof ci);
    ci.channel_id = 70; ci.kind = OCW_CHANNEL_KIND_DM; ci.joined = 1; ci.peer_id = 2; ci.name = ocw_slice_str("");
    FEED_STEP(s, ocw_encode_channel_info, &ci);
    const oca_channel *c = oca_model_channel((oca_model *)m, 70);
    CHECK(c && c->peer_id == 2 && !c->n_peers);
    uint64_t who[2] = { 3, 4 };
    oca_client_add_to_dm(s->cl, 70, OCW_DM_HISTORY_FROM_NOW, who, 2);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_ADD_TO_DM, &p) && ocw_decode_add_to_dm(&p, &ad) == OCW_OK);
    CHECK(ad.channel_id == 70 && ad.history == OCW_DM_HISTORY_FROM_NOW && ad.count == 2 && ad.user_ids[0] == 3 && ad.user_ids[1] == 4);
    ci.peer_id = 0; ci.n_peers = 4;
    for (int i = 0; i < 4; i++) ci.peers[i] = (uint64_t)i + 1;
    FEED_STEP(s, ocw_encode_channel_info, &ci);
    c = oca_model_channel((oca_model *)m, 70);
    CHECK(c && c->n_peers == 4 && !c->peer_id && m->dm_exists_seq == 0);
    /* Refused: the other conversation, each time it happens; this one as it was. */
    uint8_t id[8] = { 0, 0, 0, 0, 0, 0, 1, 44 };
    ocw_error er = { OCW_ERR_DM_EXISTS, 0, { id, sizeof id }, ocw_slice_str("exists") };
    uint32_t errs = m->error_seq;
    for (uint32_t k = 1; k <= 2; k++) {
        oca_client_add_to_dm(s->cl, 70, OCW_DM_HISTORY_FULL, who, 1);
        sc_step(s);
        CHECK(sc_read(s, OCW_MSG_ADD_TO_DM, &p) && ocw_decode_add_to_dm(&p, &ad) == OCW_OK && ad.history == OCW_DM_HISTORY_FULL && ad.count == 1);
        FEED_STEP(s, ocw_encode_error, &er);
        CHECK(m->dm_exists == 300 && m->dm_exists_seq == k && m->error_seq == errs);
    }
    c = oca_model_channel((oca_model *)m, 70);
    CHECK(c && c->n_peers == 4);
    /* Nobody, or nowhere: nothing asked. */
    oca_client_add_to_dm(s->cl, 70, OCW_DM_HISTORY_FULL, who, 0);
    oca_client_add_to_dm(s->cl, 0, OCW_DM_HISTORY_FULL, who, 1);
    sc_step(s);
    CHECK(!sc_read(s, OCW_MSG_ADD_TO_DM, &p));
    sc_stop(s);
}

/* A send the workspace's content check refused (DLP.md): it leaves the
 * outbox, never to be resent; its text and channel are kept for the composer,
 * and the reason said. Unavailable says to try again. */
static void test_send_refused_model(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    uint32_t seq0 = m->refused_seq;
    oca_client_send(s->cl, 1, "the merger is on");
    sc_step(s);
    ocw_rbuf p; ocw_send snd;
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK);
    CHECK(oca_client_outbox_pending(s->cl) == 1);
    uint8_t idem[OCW_IDEM_SIZE];
    memcpy(idem, snd.idem, OCW_IDEM_SIZE);
    ocw_error er = { OCW_ERR_DLP_BLOCKED, 0, { idem, OCW_IDEM_SIZE }, ocw_slice_str("that is not allowed here") };
    FEED_STEP(s, ocw_encode_error, &er);
    CHECK(oca_client_outbox_pending(s->cl) == 0);
    CHECK(m->refused_seq == seq0 + 1 && m->refused_channel == 1 && m->refused_text && !strcmp(m->refused_text, "the merger is on"));
    CHECK(!strcmp(m->last_error, "Not sent: that is not allowed here") && m->last_error_code == OCW_ERR_DLP_BLOCKED);
    CHECK(!channel_has_body(m, 1, "the merger is on"));
    oca_client_send(s->cl, 1, "second try");
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK);
    memcpy(idem, snd.idem, OCW_IDEM_SIZE);
    ocw_error un = { OCW_ERR_DLP_UNAVAILABLE, 0, { idem, OCW_IDEM_SIZE }, ocw_slice_str("ignored") };
    FEED_STEP(s, ocw_encode_error, &un);
    CHECK(oca_client_outbox_pending(s->cl) == 0);
    CHECK(m->refused_seq == seq0 + 2 && !strcmp(m->refused_text, "second try"));
    CHECK(!strcmp(m->last_error, "Not sent: content checking is unavailable, try again"));
    sc_stop(s);
}

/* A channel's bookmarks: asked for once as it is first opened; each list
 * replaces the one before; changes go as their frames. */
static void test_bookmarks_model(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    oca_client_backfill(s->cl, 1);
    sc_step(s);
    ocw_rbuf p;
    ocw_list_bookmarks lb;
    CHECK(sc_read(s, OCW_MSG_LIST_BOOKMARKS, &p) && ocw_decode_list_bookmarks(&p, &lb) == OCW_OK && lb.channel_id == 1);
    sc_drop(s);
    oca_client_backfill(s->cl, 1);                       /* once */
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_LIST_BOOKMARKS) == 0);
    static ocw_bookmarks bl;
    memset(&bl, 0, sizeof bl);
    bl.channel_id = 1; bl.n = 2;
    bl.items[0].id = 5; bl.items[0].title = ocw_slice_str("Design"); bl.items[0].address = ocw_slice_str("https://example.com/d");
    bl.items[1].id = 6; bl.items[1].title = ocw_slice_str("Board"); bl.items[1].address = ocw_slice_str("https://example.com/b");
    bl.items[1].as_tab = 1;
    FEED_STEP(s, ocw_encode_bookmarks, &bl);
    const oca_channel *ch = oca_model_channel((oca_model *)m, 1);
    CHECK(ch && ch->bookmarks_known && ch->n_bookmarks == 2 && ch->bookmarks[1].id == 6 &&
          !strcmp(ch->bookmarks[0].title, "Design") && !strcmp(ch->bookmarks[1].address, "https://example.com/b") &&
          !ch->bookmarks[0].as_tab && ch->bookmarks[1].as_tab);
    /* The tabs hidden in it, as CHANNEL_INFO says. */
    {
        ocw_channel_info hi; memset(&hi, 0, sizeof hi);
        hi.channel_id = 1; hi.kind = OCW_CHANNEL_KIND; hi.name = ocw_slice_str("general"); hi.is_public = hi.joined = 1;
        hi.hidden_tabs = OCW_TAB_FILES;
        FEED_STEP(s, ocw_encode_channel_info, &hi);
        ch = oca_model_channel((oca_model *)m, 1);
        CHECK(ch && ch->hidden_tabs == OCW_TAB_FILES && ch->n_bookmarks == 2);
    }
    bl.n = 1; bl.items[0] = bl.items[1];
    FEED_STEP(s, ocw_encode_bookmarks, &bl);
    ch = oca_model_channel((oca_model *)m, 1);
    CHECK(ch && ch->n_bookmarks == 1 && ch->bookmarks[0].id == 6);
    bl.n = 0;
    FEED_STEP(s, ocw_encode_bookmarks, &bl);
    ch = oca_model_channel((oca_model *)m, 1);
    CHECK(ch && ch->n_bookmarks == 0 && ch->bookmarks_known);
    /* Changes, as frames. */
    sc_drop(s);
    oca_client_set_bookmark(s->cl, 1, 0, "Plan", "https://example.com/p", 1);
    oca_client_move_bookmark(s->cl, 1, 6, 0);
    oca_client_remove_bookmark(s->cl, 1, 6);
    sc_step(s);
    ocw_set_bookmark sb; ocw_move_bookmark mb; ocw_remove_bookmark rb;
    CHECK(sc_read(s, OCW_MSG_SET_BOOKMARK, &p) && ocw_decode_set_bookmark(&p, &sb) == OCW_OK && sb.bookmark_id == 0 &&
          slice_is(sb.title, "Plan") && slice_is(sb.address, "https://example.com/p") && sb.as_tab == 1);
    CHECK(sc_read(s, OCW_MSG_MOVE_BOOKMARK, &p) && ocw_decode_move_bookmark(&p, &mb) == OCW_OK && mb.bookmark_id == 6 && mb.position == 0);
    CHECK(sc_read(s, OCW_MSG_REMOVE_BOOKMARK, &p) && ocw_decode_remove_bookmark(&p, &rb) == OCW_OK && rb.bookmark_id == 6);
    sc_stop(s);
}

static void test_multi_file_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    const char *fp3[3] = { tpath("core_pf0.txt"), tpath("core_pf1.bin"), tpath("core_pf2.txt") };
    const size_t fsz[3] = { 10, 2000, 1 };   /* the middle one spans chunks */
    for (int k = 0; k < 3; k++) {
        uint8_t b[2000];
        memset(b, 'a' + k, sizeof b);
        CHECK(write_file(fp3[k], b, fsz[k]) == 0);
    }
    uint64_t tag = oca_client_post_files(s->cl, 1, 0, fp3, 3, "three files", 0);
    CHECK(tag != 0);
    char name[128], mime[64]; uint8_t *got = NULL; size_t len = 0;
    static const char *const names[3] = { "core_pf0.txt", "core_pf1.bin", "core_pf2.txt" };
    for (int k = 0; k < 3; k++) {
        CHECK(sc_serve_upload(s, 91 + (uint64_t)k, 1000, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
        CHECK(strcmp(name, names[k]) == 0 && len == fsz[k] && got && got[0] == 'a' + k);
        free(got);
    }
    ocw_rbuf p; ocw_send snd;
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK && snd.n_attach == 3 &&
          snd.attach_ids[0] == 91 && snd.attach_ids[1] == 92 && snd.attach_ids[2] == 93 &&
          slice_is(snd.body, "three files"));
    const oca_xfer_state *xs = oca_model_xfer(m, tag);
    CHECK(xs && xs->phase == 0 && xs->file == 3);       /* written, and past its last file */
    sc_ack(s, snd.idem, 1);
    xs = oca_model_xfer(m, tag);
    CHECK(xs && xs->phase == 1 && xs->file == 2 && xs->done == 1 && xs->total == 1 && !strcmp(m->status, "posted 3 files"));
    {   /* As it comes back: the files in order, named and sized. */
        ocw_attach_entry at[3];
        memset(at, 0, sizeof at);
        for (int k = 0; k < 3; k++) {
            at[k].id = 91 + (uint64_t)k; at[k].filename = ocw_slice_str(names[k]);
            at[k].mime = ocw_slice_str("text/plain"); at[k].size = fsz[k];
            at[k].title = at[k].language = ocw_slice_str("");
        }
        sc_feed_files_msg(s, 130, "three files", at, 3);
        sc_step(s);
        const oca_msg *pm = channel_msg_by_body(m, 1, "three files");
        CHECK(pm && pm->n_attach == 3);
        if (pm && pm->n_attach == 3) {
            CHECK(strcmp(pm->attach[0].filename, "core_pf0.txt") == 0 && pm->attach[0].size == 10);
            CHECK(strcmp(pm->attach[1].filename, "core_pf1.bin") == 0 && pm->attach[1].size == 2000);
            CHECK(strcmp(pm->attach[2].filename, "core_pf2.txt") == 0 && pm->attach[2].size == 1);
        }
    }
    /* Into a thread: a reply carrying it. */
    uint64_t rt = oca_client_post_files(s->cl, 1, 130, fp3, 1, "one in the thread", 0);
    CHECK(rt != 0);
    CHECK(sc_serve_upload(s, 94, 1000, 2, NULL, 0, NULL, 0, NULL, &got, &len));
    free(got);
    ocw_send_reply sr;
    CHECK(sc_read(s, OCW_MSG_SEND_REPLY, &p) && ocw_decode_send_reply(&p, &sr) == OCW_OK && sr.parent_id == 130 &&
          sr.n_attach == 1 && sr.attach_ids[0] == 94 && slice_is(sr.body, "one in the thread"));
    CHECK(sc_count(s, OCW_MSG_SEND) == 0);
    sc_ack(s, sr.idem, 1);
    CHECK(oca_model_xfer(m, rt) && oca_model_xfer(m, rt)->phase == 1);
    /* A file missing from the middle: a failure at it, and no message. */
    const char *bad[3] = { fp3[0], tpath("core_pf_missing.txt"), fp3[2] };
    uint64_t bt = oca_client_post_files(s->cl, 1, 0, bad, 3, "never posted", 0);
    CHECK(sc_serve_upload(s, 95, 1000, 2, NULL, 0, NULL, 0, NULL, &got, &len));
    free(got);
    sc_step(s);
    CHECK(oca_model_xfer(m, bt) && oca_model_xfer(m, bt)->phase == 2 && oca_model_xfer(m, bt)->file == 1);
    CHECK(sc_count(s, OCW_MSG_SEND) == 0 && sc_count(s, OCW_MSG_UPLOAD_BEGIN) == 0);
    /* No more than the wire carries, and nothing empty. */
    const char *many[OCW_MAX_ATTACH + 1];
    for (size_t i = 0; i <= OCW_MAX_ATTACH; i++) many[i] = fp3[0];
    CHECK(oca_client_post_files(s->cl, 1, 0, many, OCW_MAX_ATTACH + 1, "", 0) == 0);
    CHECK(oca_client_post_files(s->cl, 1, 0, many, 0, "", 0) == 0);
    const char *blank[1] = { "" };
    CHECK(oca_client_post_files(s->cl, 1, 0, blank, 1, "", 0) == 0);
    /* An image pasted from the clipboard, beside a file. */
    {
        uint8_t *img = malloc(3000);
        CHECK(img != NULL);
        if (img) {
            for (size_t i = 0; i < 3000; i++) img[i] = (uint8_t)(i * 7);
            uint8_t want[3000];
            memcpy(want, img, sizeof want);
            oca_post_item items[2];
            memset(items, 0, sizeof items);
            items[0].data = img; items[0].len = 3000; items[0].name = "pasted-image-1.png";
            items[1].path = fp3[0];
            uint64_t it = oca_client_post_items(s->cl, 1, 0, items, 2, "pasted", 0);
            CHECK(it != 0);
            free(img);
            uint64_t declared = 0;
            CHECK(sc_serve_upload(s, 96, 1000, 2, name, sizeof name, mime, sizeof mime, &declared, &got, &len));
            CHECK(strcmp(name, "pasted-image-1.png") == 0 && strcmp(mime, "image/png") == 0 && declared == 3000 &&
                  len == 3000 && got && memcmp(got, want, 3000) == 0);
            free(got);
            CHECK(sc_serve_upload(s, 97, 1000, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
            CHECK(strcmp(name, "core_pf0.txt") == 0);
            free(got);
            CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK && snd.n_attach == 2 &&
                  snd.attach_ids[0] == 96 && snd.attach_ids[1] == 97 && slice_is(snd.body, "pasted"));
        }
        /* Exactly one of a path and bytes, and bytes need a name. */
        uint8_t one = 1;
        oca_post_item both = { fp3[0], &one, 1, "x.png", NULL };
        oca_post_item unnamed = { NULL, &one, 1, NULL, NULL };
        oca_post_item neither = { NULL, NULL, 0, "x.png", NULL };
        CHECK(oca_client_post_items(s->cl, 1, 0, &both, 1, "", 0) == 0);
        CHECK(oca_client_post_items(s->cl, 1, 0, &unnamed, 1, "", 0) == 0);
        CHECK(oca_client_post_items(s->cl, 1, 0, &neither, 1, "", 0) == 0);
    }
    for (int k = 0; k < 3; k++) unlink(fp3[k]);
    sc_stop(s);
}

/* Agents (docs/details/MCP.md §3.1): making one asks with its name, its
 * token's name and the scopes; the token comes back once, held until taken and
 * then gone; the roster marks the agent as one, and no person as one; its
 * token list holds the token, named, without the token; removing it is asked. */
static void test_agent_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p;
    oca_client_create_agent(s->cl, "Robo", "first", "chat:write im:history");
    sc_step(s);
    ocw_create_agent ca;
    CHECK(sc_read(s, OCW_MSG_CREATE_AGENT, &p) && ocw_decode_create_agent(&p, &ca) == OCW_OK &&
          slice_is(ca.name, "Robo") && slice_is(ca.token_name, "first") && slice_is(ca.scopes, "chat:write im:history"));
    ocw_agent_token at = { 50, 60, ocw_slice_str(OCW_PRINCIPAL_TOKEN_PREFIX "c2VjcmV0LXRva2VuLWJ5dGVz"),
                           ocw_slice_str("chat:write im:history") };
    FEED_STEP(s, ocw_encode_agent_token, &at);
    CHECK(m->agent_token[0] != '\0');
    char tok[96], scopes[128];
    uint64_t agent = 0, tid = 0;
    CHECK(oca_model_take_agent_token((oca_model *)m, tok, sizeof tok, &agent, &tid, scopes, sizeof scopes) == 1);
    CHECK(agent == 50 && tid == 60 && strncmp(tok, OCW_PRINCIPAL_TOKEN_PREFIX, strlen(OCW_PRINCIPAL_TOKEN_PREFIX)) == 0);
    CHECK(strcmp(scopes, "chat:write im:history") == 0);
    CHECK(oca_model_take_agent_token((oca_model *)m, tok, sizeof tok, NULL, NULL, NULL, 0) == 0);
    {   /* The roster, with the agent in it. */
        static const char *names[4] = { "dana", "erik", "faye", "Robo" };
        ocw_user_list_entry u[4];
        memset(u, 0, sizeof u);
        for (int i = 0; i < 4; i++) {
            u[i].user_id = i < 3 ? DANA + (uint64_t)i : 50;
            u[i].role = i == 0 ? OCW_ROLE_OWNER : OCW_ROLE_MEMBER;
            u[i].display_name = ocw_slice_str(names[i]);
            u[i].email = u[i].title = u[i].timezone = u[i].status_emoji = u[i].status_text = ocw_slice_str("");
            u[i].full_name = u[i].pronouns = u[i].voice_id = u[i].ooo_message = ocw_slice_str("");
            u[i].flags = i == 3 ? OCW_USER_AGENT : 0;
        }
        ocw_user_list l = { 4, u };
        FEED_STEP(s, ocw_encode_user_list, &l);
    }
    CHECK(oca_model_user_is_agent(m, 50));
    CHECK(!oca_model_user_is_agent(m, DANA));
    oca_client_list_agent_tokens(s->cl, 50);
    sc_step(s);
    ocw_list_agent_tokens lt;
    CHECK(sc_read(s, OCW_MSG_LIST_AGENT_TOKENS, &p) && ocw_decode_list_agent_tokens(&p, &lt) == OCW_OK &&
          lt.agent_id == 50);
    ocw_agent_token_entry te; memset(&te, 0, sizeof te);
    te.token_id = 60; te.name = ocw_slice_str("first"); te.scopes = ocw_slice_str("chat:write im:history");
    te.created_by = DANA; te.last_used_from = ocw_slice_str("");
    ocw_agent_token_list tl = { 50, 1, &te };
    FEED_STEP(s, ocw_encode_agent_token_list, &tl);
    CHECK(m->atokens_agent == 50 && m->n_atokens == 1);
    CHECK(m->n_atokens == 1 && strcmp(m->atokens[0].name, "first") == 0 && m->atokens[0].id == 60);
    oca_client_remove_agent(s->cl, 50);
    sc_step(s);
    ocw_remove_agent ra;
    CHECK(sc_read(s, OCW_MSG_REMOVE_AGENT, &p) && ocw_decode_remove_agent(&p, &ra) == OCW_OK && ra.agent_id == 50);
    sc_stop(s);
}

/* A person's AI clients (AUTH.md §8.13): a code entered as typed goes as
 * typed; the request it names -- the client and where it returns -- is shown;
 * approved for 90 days, decided; a code used is refused; the list of mine and
 * the owner's view of everyone's are asked for and shown; revoking empties
 * mine. */
static void test_mcp_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p;
    oca_client_connection_code(s->cl, "bcdf-ghjk");
    sc_step(s);
    ocw_connection_code cc;
    CHECK(sc_read(s, OCW_MSG_CONNECTION_CODE, &p) && ocw_decode_connection_code(&p, &cc) == OCW_OK &&
          slice_is(cc.code, "bcdf-ghjk"));
    ocw_connection_request cr = { ocw_slice_str("BCDFGHJK"), ocw_slice_str("Desk AI"), ocw_slice_str("http://127.0.0.1:9/cb") };
    FEED_STEP(s, ocw_encode_connection_request, &cr);
    CHECK(m->conn_req_open);
    CHECK(strcmp(m->conn_req_client, "Desk AI") == 0 && strcmp(m->conn_req_return, "http://127.0.0.1:9/cb") == 0);   /* contract: the request's own */
    oca_client_connection_decide(s->cl, m->conn_req_code, 1, 90);
    sc_step(s);
    ocw_connection_decide cd;
    CHECK(sc_read(s, OCW_MSG_CONNECTION_DECIDE, &p) && ocw_decode_connection_decide(&p, &cd) == OCW_OK &&
          slice_is(cd.code, "BCDFGHJK") && cd.approve == 1 && cd.lifetime_days == 90);
    ocw_connection_decided dd = { 1, ocw_slice_str("Desk AI") };
    FEED_STEP(s, ocw_encode_connection_decided, &dd);
    CHECK(m->conn_decided == 1);
    CHECK(!m->conn_req_open && strcmp(m->conn_decided_client, "Desk AI") == 0);   /* contract: the request's own */
    /* Used: entered again, it is refused. */
    oca_client_connection_code(s->cl, "BCDF-GHJK");
    sc_step(s);
    sc_feed_error(s, OCW_ERR_UNKNOWN_CODE);
    sc_step(s);
    CHECK(m->last_error_code == OCW_ERR_UNKNOWN_CODE);
    sc_drop(s);
    oca_client_list_connections(s->cl, 0);
    sc_step(s);
    ocw_list_connections lc;
    CHECK(sc_read(s, OCW_MSG_LIST_CONNECTIONS, &p) && ocw_decode_list_connections(&p, &lc) == OCW_OK && lc.all == 0);
    ocw_connection_entry ce; memset(&ce, 0, sizeof ce);
    ce.connection_id = 3; ce.user_id = DANA; ce.user_name = ocw_slice_str("dana"); ce.client_name = ocw_slice_str("Desk AI");
    ce.created_at_ms = 5; ce.lifetime_days = 90;
    ocw_connection_list cl = { 0, 1, &ce };
    FEED_STEP(s, ocw_encode_connection_list, &cl);
    CHECK(m->n_my_conns == 1);
    CHECK(m->my_conns[0].user_id == m->user_id && m->my_conns[0].lifetime_days == 90 &&
          strcmp(m->my_conns[0].client_name, "Desk AI") == 0);   /* contract: the stored name */
    oca_client_list_connections(s->cl, 1);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_LIST_CONNECTIONS, &p) && ocw_decode_list_connections(&p, &lc) == OCW_OK && lc.all == 1);
    cl.all = 1;
    FEED_STEP(s, ocw_encode_connection_list, &cl);
    CHECK(m->all_conns_known && m->n_all_conns == 1);
    oca_client_revoke_connection(s->cl, m->my_conns[0].id, 0);
    sc_step(s);
    ocw_revoke_connection rc;
    CHECK(sc_read(s, OCW_MSG_REVOKE_CONNECTION, &p) && ocw_decode_revoke_connection(&p, &rc) == OCW_OK &&
          rc.connection_id == 3 && rc.all == 0);
    ocw_connection_list none = { 0, 0, NULL };
    FEED_STEP(s, ocw_encode_connection_list, &none);
    CHECK(m->n_my_conns == 0);
    sc_stop(s);
}

/* Incoming webhooks (REQ-170): one minted on a channel answers with its
 * token, shown once; the overlay asks for the list and shows the labelled
 * entry; deleting it asks, and the row goes when the daemon says so. */
static void test_webhook_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p;
    oca_client_create_webhook(s->cl, 1, "ci-bot");
    sc_step(s);
    ocw_create_webhook cw;
    CHECK(sc_read(s, OCW_MSG_CREATE_WEBHOOK, &p) && ocw_decode_create_webhook(&p, &cw) == OCW_OK &&
          cw.channel_id == 1 && slice_is(cw.label, "ci-bot"));
    uint8_t raw[32];
    for (int i = 0; i < 32; i++) raw[i] = (uint8_t)(i * 9 + 1);
    ocw_webhook_info wi = { 5, 1, { raw, sizeof raw } };
    FEED_STEP(s, ocw_encode_webhook_info, &wi);
    CHECK(m->webhook_token[0] != '\0' && m->webhook_new_id == 5);
    oca_client_webhooks(s->cl, 1);
    sc_step(s);
    ocw_list_webhooks lw;
    CHECK(sc_read(s, OCW_MSG_LIST_WEBHOOKS, &p) && ocw_decode_list_webhooks(&p, &lw) == OCW_OK && lw.channel_id == 1);
    ocw_webhook_list_entry we = { 5, 1, ocw_slice_str("ci-bot"), 0 };
    ocw_webhook_list wl = { 1, &we };
    FEED_STEP(s, ocw_encode_webhook_list, &wl);
    CHECK(m->weblist_open && m->n_webhooks >= 1);
    int found = 0;
    for (size_t j = 0; j < m->n_webhooks; j++)
        if (m->webhooks[j].webhook_id == 5 && strcmp(m->webhooks[j].label, "ci-bot") == 0) found = 1;
    CHECK(found);
    oca_client_delete_webhook(s->cl, 5);
    sc_step(s);
    ocw_delete_webhook dw;
    CHECK(sc_read(s, OCW_MSG_DELETE_WEBHOOK, &p) && ocw_decode_delete_webhook(&p, &dw) == OCW_OK && dw.webhook_id == 5);
    ocw_webhook_deleted wd = { 5 };
    FEED_STEP(s, ocw_encode_webhook_deleted, &wd);
    CHECK(m->n_webhooks == 0);
    oca_client_close_webhooks(s->cl);
    sc_stop(s);
}

/* Roles and members (REQ-030/033): a promotion asked for and folded in;
 * an invitation minted and shown once, its text naming it; this daemon offers
 * local accounts and no provider, as its AUTH_CHALLENGE said; a refusal is told
 * in this client's words for its code; an address goes on the wire trimmed, and
 * a refused invitation leaves no token; and a member removed is marked so
 * wherever a name is shown, the DM with him kept. */
static void test_roles_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    sc_feed_info(s, 9, "", OCW_CHANNEL_KIND_DM, 1, ERIK);
    sc_step(s);
    sc_drop(s);
    const oca_model *m = sc_model(s);
    ocw_rbuf p;
    oca_client_set_role(s->cl, ERIK, OCW_ROLE_ADMIN);
    sc_step(s);
    ocw_set_role sr;
    CHECK(sc_read(s, OCW_MSG_SET_ROLE, &p) && ocw_decode_set_role(&p, &sr) == OCW_OK &&
          sr.user_id == ERIK && sr.role == OCW_ROLE_ADMIN);
    ocw_user_updated uu = { ERIK, OCW_ROLE_ADMIN, 0 };
    FEED_STEP(s, ocw_encode_user_updated, &uu);
    CHECK(member_role(m, ERIK) == OCW_ROLE_ADMIN);
    oca_client_invite_user(s->cl, OCW_ROLE_MEMBER);
    sc_step(s);
    ocw_invite_user iu;
    CHECK(sc_read(s, OCW_MSG_INVITE_USER, &p) && ocw_decode_invite_user(&p, &iu) == OCW_OK &&
          iu.role == OCW_ROLE_MEMBER && iu.email.len == 0);
    ocw_invite_created ic = { ocw_slice_str("0f1e2d3c4b5a69788796a5b4c3d2e1f0"), OCW_ROLE_MEMBER, 0, 1 };
    FEED_STEP(s, ocw_encode_invite_created, &ic);
    CHECK(m->invite_token[0] != '\0' && m->invite_role == OCW_ROLE_MEMBER);
    CHECK(oca_model_offers_local(m) && !oca_model_offers_browser(m));
    char text[1024];
    CHECK(oca_model_invitation_text(m, "127.0.0.1", NULL, text, sizeof text) > 0 && strstr(text, m->invite_token) != NULL);
    uint32_t seq = m->error_seq;
    oca_client_set_role(s->cl, m->user_id, OCW_ROLE_MEMBER);   /* the only owner */
    sc_step(s);
    sc_feed_error(s, OCW_ERR_LAST_OWNER);
    sc_step(s);
    CHECK(m->error_seq != seq && m->last_error_kind == OCA_CERR_REFUSED && m->last_error_code == OCW_ERR_LAST_OWNER &&
          strcmp(m->last_error, ocw_error_text(OCW_ERR_LAST_OWNER)) == 0);
    sc_drop(s);
    seq = m->error_seq;
    oca_client_invite(s->cl, OCW_ROLE_MEMBER, "  lee@partner.example \n", 1);
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_INVITE_USER, &p) && ocw_decode_invite_user(&p, &iu) == OCW_OK &&
          slice_is(iu.email, "lee@partner.example"));
    sc_feed_error(s, OCW_ERR_INVITE_UNREDEEMABLE);
    sc_step(s);
    CHECK(m->error_seq != seq && m->last_error_kind == OCA_CERR_REFUSED && m->last_error_code == OCW_ERR_INVITE_UNREDEEMABLE);
    CHECK(m->invite_token[0] == '\0');
    oca_client_remove_user(s->cl, ERIK);
    sc_step(s);
    ocw_remove_user ru;
    CHECK(sc_read(s, OCW_MSG_REMOVE_USER, &p) && ocw_decode_remove_user(&p, &ru) == OCW_OK && ru.user_id == ERIK);
    uu.disabled = 1;
    FEED_STEP(s, ocw_encode_user_updated, &uu);
    CHECK(member_disabled(m, ERIK) == 1);
    const char *nm = oca_model_user_name(m, ERIK);
    CHECK(nm && strncmp(nm, "erik", 4) == 0 && strlen(nm) > 4);   /* his name, marked */
    CHECK(oca_model_user_disabled(m, ERIK) == 1);
    CHECK(dm_with_peer(m, ERIK) != 0);
    sc_stop(s);
}

/* The speech of one message, sent as the daemon sends it: the bytes it rendered. */
static void sc_feed_speech(stc *s, uint64_t mid, const uint8_t *audio, size_t n) {
    ocw_audio_info ai = { mid, 1000, n };
    FEED(s, ocw_encode_audio_info, &ai);
    ocw_audio_chunk ac = { mid, 0, { audio, n } };
    FEED(s, ocw_encode_audio_chunk, &ac);
    ocw_audio_end ae = { mid };
    FEED_STEP(s, ocw_encode_audio_end, &ae);
}

/* Which message's speech the client asked for next, or 0. */
static uint64_t sc_audio_asked(stc *s) {
    ocw_rbuf p; ocw_audio_get ag;
    return sc_read(s, OCW_MSG_AUDIO_GET, &p) && ocw_decode_audio_get(&p, &ag) == OCW_OK ? ag.message_id : 0;
}

/* Talking mode (REQ-291-295, ARCH-111): the daemon's voices arrive with the
 * connection; nothing said before the toggle is read; once on, the speech of
 * what arrives is asked for one message at a time, in order, the next waiting
 * while one plays; what the listener types is not read back; a message with
 * nothing to say is passed over without stalling the queue; and turning it off
 * forgets the queue. No speech worker: the speech is bytes the test sends. */
static void test_read_aloud_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    const oca_model *m = sc_model(s);
    static const char *const caps[] = { OCW_CAP_TTS };
    sc_feed_caps(s, caps, 1);
    ocw_tts_info ti; memset(&ti, 0, sizeof ti);
    ti.model_version = ocw_slice_str(CORE_TTS_VERSION); ti.count = 2;
    ti.voices[0].id = ocw_slice_str("core-voice-m"); ti.voices[0].label = ocw_slice_str(core_tts_voice_label(0));
    ti.voices[1].id = ocw_slice_str("core-voice-f"); ti.voices[1].label = ocw_slice_str(core_tts_voice_label(1));
    ti.voices[0].lang = ti.voices[1].lang = ocw_slice_str("en-US");
    ti.preview = ocw_slice_str(CORE_TTS_PREVIEW);
    FEED_STEP(s, ocw_encode_tts_info, &ti);
    CHECK(oca_model_tts_available(m));
    CHECK(oca_model_tts_voice_count(m) == 2);
    CHECK(strcmp(oca_model_tts_voice(m, 0)->id, "core-voice-m") == 0);
    CHECK(strcmp(oca_model_tts_voice(m, 1)->label, core_tts_voice_label(1)) == 0);
    CHECK(strcmp(oca_model_tts_preview(m), CORE_TTS_PREVIEW) == 0);
    CHECK(strcmp(oca_model_tts_voice_label(m, "core-voice-f"), core_tts_voice_label(1)) == 0);
    CHECK(strcmp(oca_model_tts_voice_label(m, "nope"), "") == 0);
    sc_drop(s);

    /* Off by default: what was said before the toggle is not read. */
    CHECK(oca_model_listening_channel(m) == 0);
    sc_feed_msg(s, 300, 1, ERIK, "Said before anyone was listening.");
    sc_step(s);
    CHECK(channel_has_body(m, 1, "Said before anyone was listening."));
    CHECK(oca_model_listen_queued(m) == 0);
    oca_client_listen(s->cl, 1, 1);
    CHECK(oca_model_listening_channel(m) == 1);

    /* From now on: the speech of what arrives, in order. */
    static const uint8_t SPEECH[] = "an opus mp4's bytes";
    sc_feed_msg(s, 301, 1, ERIK, "The first thing to be read aloud.");
    sc_step(s);                  /* folded, and its speech asked for */
    sc_step(s);
    CHECK(sc_audio_asked(s) == 301);
    sc_feed_speech(s, 301, SPEECH, sizeof SPEECH);
    uint8_t *mp4 = NULL; size_t mlen = 0;
    uint64_t spoken = oca_model_listen_take_audio((oca_model *)m, &mp4, &mlen);
    CHECK(spoken == 301 && mp4 && mlen == sizeof SPEECH && memcmp(mp4, SPEECH, mlen) == 0);
    free(mp4); mp4 = NULL;
    CHECK(oca_model_listen_playing(m) == spoken);

    /* The next message waits its turn while that one is playing. */
    sc_feed_msg(s, 302, 1, ERIK, "The second thing to be read aloud.");
    sc_step(s);
    sc_step(s);
    CHECK(m->n_listen_queue == 1 && sc_count(s, OCW_MSG_AUDIO_GET) == 0);
    oca_client_listen_done(s->cl);                       /* the frontend finished playing */
    sc_step(s);
    CHECK(sc_audio_asked(s) == 302);
    sc_feed_speech(s, 302, SPEECH, sizeof SPEECH);
    uint64_t second = oca_model_listen_take_audio((oca_model *)m, &mp4, &mlen);
    CHECK(second == 302 && second != spoken);
    free(mp4); mp4 = NULL;
    oca_client_listen_done(s->cl);

    /* What the listener types is not read back to them; what is offered next
     * is the next person's. */
    sc_feed_msg(s, 303, 1, DANA, "Typed by the listener, not read aloud.");
    sc_feed_msg(s, 304, 1, ERIK, "Said after the listener's own line.");
    sc_step(s);
    sc_step(s);
    uint64_t asked = sc_audio_asked(s);
    CHECK(asked == 304 && asked != 303);
    CHECK(sc_count(s, OCW_MSG_AUDIO_GET) == 0);
    sc_feed_speech(s, 304, SPEECH, sizeof SPEECH);
    uint64_t next = oca_model_listen_take_audio((oca_model *)m, &mp4, &mlen);
    CHECK(next != 0 && next == body_id(m, 1, "Said after the listener's own line."));
    CHECK(next != body_id(m, 1, "Typed by the listener, not read aloud."));
    free(mp4); mp4 = NULL;
    oca_client_listen_done(s->cl);

    /* A message with nothing to say is passed over, and the one after it is
     * still spoken: the queue does not stall on it (REQ-294). */
    uint32_t skipped_before = oca_model_listen_skipped(m);
    sc_feed_msg(s, 305, 1, ERIK, "\xF0\x9F\x8E\x89");
    sc_feed_msg(s, 306, 1, ERIK, "And on to the next one.");
    sc_step(s);
    sc_step(s);
    CHECK(sc_audio_asked(s) == 305);
    sc_feed_error(s, OCW_ERR_NOT_RENDERABLE);
    sc_step(s);
    sc_step(s);
    CHECK(sc_audio_asked(s) == 306);
    sc_feed_speech(s, 306, SPEECH, sizeof SPEECH);
    uint64_t third = oca_model_listen_take_audio((oca_model *)m, &mp4, &mlen);
    CHECK(third == 306);
    CHECK(oca_model_listen_skipped(m) > skipped_before);
    free(mp4); mp4 = NULL;
    oca_client_listen_done(s->cl);

    /* Turning it off forgets the queue; a later message is not spoken. */
    oca_client_listen(s->cl, 1, 0);
    CHECK(oca_model_listening_channel(m) == 0 && oca_model_listen_queued(m) == 0);
    sc_feed_msg(s, 307, 1, ERIK, "Nobody is listening to this one.");
    sc_step(s);
    sc_step(s);
    CHECK(channel_has_body(m, 1, "Nobody is listening to this one."));
    CHECK(sc_count(s, OCW_MSG_AUDIO_GET) == 0);
    uint8_t *none = NULL; size_t nlen = 0;
    CHECK(oca_model_listen_take_audio((oca_model *)m, &none, &nlen) == 0);
    sc_stop(s);
}

/* The segment the client sent, read back whole: its id, mode and conversation. */
static uint32_t sc_stt_read(stc *s, uint8_t mode, uint64_t channel, int16_t code) {
    ocw_rbuf p; ocw_stt_begin sb; ocw_stt_chunk ch; ocw_stt_end se;
    if (!sc_read(s, OCW_MSG_STT_BEGIN, &p) || ocw_decode_stt_begin(&p, &sb) != OCW_OK) return 0;
    if (sb.mode != mode || sb.channel_id != channel || sb.sample_count != 8000) return 0;
    if (!sc_read(s, OCW_MSG_STT_CHUNK, &p) || ocw_decode_stt_chunk(&p, &ch) != OCW_OK || ch.segment_id != sb.segment_id ||
        ch.data.len < 2 || (int16_t)(ch.data.ptr[0] | ch.data.ptr[1] << 8) != code) return 0;
    if (!sc_read(s, OCW_MSG_STT_END, &p) || ocw_decode_stt_end(&p, &se) != OCW_OK || se.segment_id != sb.segment_id) return 0;
    return sb.segment_id;
}

static void sc_feed_heard(stc *s, uint32_t seg, uint64_t posted, const char *text) {
    ocw_stt_text st = { seg, posted, ocw_slice_str(text) };
    FEED_STEP(s, ocw_encode_stt_text, &st);
}

/* A video message's transcript (VIDEO-MESSAGES.md §10b): each segment of the
 * recording's speech goes to the recognizer in transcript mode, its words come
 * back by segment -- neither the composer's nor posted -- and with their start
 * times become the transcript, which is uploaded after the video as a text
 * file and named, with its words, in the video's media facts. Read back, it is
 * its lines, and the caption at a time is the line then. */
static void test_vm_transcript_frames(void) {
    /* The transcript's form. */
    uint32_t at[3] = { 0, 1800, 4200 };
    const char *said[3] = { "  hello there ", "", "and\tagain\n" };
    char t[256];
    size_t tn = oca_transcript_build(at, said, 3, t, sizeof t);
    CHECK(tn == strlen(t) && !strcmp(t, "0\thello there\n4200\tand again\n"));
    CHECK(oca_transcript_build(at, said, 3, t, 20) == 14 && !strcmp(t, "0\thello there\n"));   /* whole lines only */
    oca_tline ln[8];
    const char *T = "0\thello there\nnot a line\n4200\tand again\n";
    CHECK(oca_transcript_parse(T, strlen(T), ln, 8) == 2 && ln[1].start_ms == 4200 && ln[1].len == 9 &&
          !memcmp(ln[1].text, "and again", 9));
    CHECK(oca_transcript_line_at(ln, 2, 0) == 0 && oca_transcript_line_at(ln, 2, 4199) == 0 &&
          oca_transcript_line_at(ln, 2, 4200) == 1 && oca_transcript_line_at(ln, 2, 4200 + OCA_CAPTION_MAX_MS + 1) == -1);

    stc *s = sc_start();
    if (!s) return;
    const oca_model *m = sc_model(s);
    static const char *const caps[] = { OCW_CAP_STT };
    sc_feed_caps(s, caps, 1);
    ocw_stt_info si = { ocw_slice_str(CORE_STT_VERSION), ocw_slice_str(CORE_STT_LANG), 30000 };
    FEED_STEP(s, ocw_encode_stt_info, &si);
    sc_drop(s);
    /* Two segments in transcript mode: their words come back by segment, for
     * no composer, and nothing is posted. */
    stt_say(s->cl, OCW_STT_MODE_TRANSCRIPT, 1, 1, 5);
    stt_say(s->cl, OCW_STT_MODE_TRANSCRIPT, 1, 1, 6);
    sc_step(s);
    uint32_t a = sc_stt_read(s, OCW_STT_MODE_TRANSCRIPT, 1, 1), b = sc_stt_read(s, OCW_STT_MODE_TRANSCRIPT, 1, 1);
    CHECK(a && b && a != b);
    const char *w = NULL;
    CHECK(!oca_model_transcript_seg(m, a, &w));
    sc_feed_heard(s, a, 0, "hello there");
    sc_feed_heard(s, b, 0, "and again");
    CHECK(oca_model_transcript_seg(m, a, &w) && !strcmp(w, "hello there"));
    CHECK(oca_model_transcript_seg(m, b, &w) && !strcmp(w, "and again"));
    char *words = NULL;
    CHECK(!oca_model_stt_take_words((oca_model *)m, 1, 0, &words));
    CHECK(sc_count(s, OCW_MSG_SEND) == 0);

    /* Posted with it: poster, video, the transcript as a text file, then the
     * media facts naming it with its words, then the message. */
    const char *ts[2] = { "hello there", "and again" };
    uint32_t st2[2] = { 0, 1800 };
    tn = oca_transcript_build(st2, ts, 2, t, sizeof t);
    uint8_t *video = malloc(2000), *poster = malloc(200);
    if (!video || !poster) { free(video); free(poster); sc_stop(s); return; }
    memset(video, 7, 2000); memset(poster, 8, 200);
    uint64_t tag = oca_client_post_video_t(s->cl, 1, 0, video, 2000, poster, 200, 4000, 640, 360, "", 0, t);
    CHECK(tag != 0);
    char name[128], mime[64]; uint8_t *got = NULL; size_t len = 0;
    CHECK(sc_serve_upload(s, 91, 1024, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
    free(got);
    CHECK(sc_serve_upload(s, 92, 1024, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
    free(got);
    CHECK(sc_serve_upload(s, 93, 1024, 2, name, sizeof name, mime, sizeof mime, NULL, &got, &len));
    CHECK(!strcmp(mime, "text/plain") && video_name_is(name, ".txt") && got && len == tn && !memcmp(got, t, tn));
    free(got);
    ocw_rbuf p; ocw_attach_media_set ms;
    CHECK(sc_read(s, OCW_MSG_ATTACH_MEDIA_SET, &p) && ocw_decode_attach_media_set(&p, &ms) == OCW_OK);
    CHECK(ms.attachment_id == 92 && ms.poster_id == 91 && ms.transcript_id == 93 && ms.transcript.len == tn &&
          !memcmp(ms.transcript.ptr, t, tn));
    ocw_attach_media_ok mo = { 92 };
    FEED_STEP(s, ocw_encode_attach_media_ok, &mo);
    ocw_send snd;
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK && snd.n_attach == 1 && snd.attach_ids[0] == 92);
    /* What comes back names the transcript. */
    ocw_attach_entry ae; memset(&ae, 0, sizeof ae);
    ae.id = 92; ae.filename = ocw_slice_str("v.mp4"); ae.mime = ocw_slice_str("video/mp4"); ae.size = 2000;
    ae.media_kind = OCW_MEDIA_VIDEO_MESSAGE; ae.duration_ms = 4000; ae.width = 640; ae.height = 360;
    ae.poster_id = 91; ae.transcript_id = 93; ae.title = ae.language = ocw_slice_str("");
    sc_feed_files_msg(s, 130, "", &ae, 1);
    sc_step(s);
    const oca_msg *vm = channel_video(m, 1);
    CHECK(vm && vm->attach[0].transcript_id == 93);
    oca_model_transcript_forget((oca_model *)m);
    CHECK(!oca_model_transcript_seg(m, a, &w));
    sc_stop(s);
}

/* Voice input (REQ-296-300, ARCH-112): offered with its limits; push to
 * talk sends the segment and the words come back for the composer they were
 * spoken into, nothing posted; words for another conversation wait for it;
 * free talk's segments are posted by the daemon, the client sending no SEND for
 * them; a refusal reaches the model as one, with its reason; and the
 * microphone has one owner. No recognizer: the words are the test's. */
static void test_voice_input_frames(void) {
    stc *s = sc_start();
    if (!s) return;
    const oca_model *m = sc_model(s);
    static const char *const caps[] = { OCW_CAP_STT };
    sc_feed_caps(s, caps, 1);
    ocw_stt_info si = { ocw_slice_str(CORE_STT_VERSION), ocw_slice_str(CORE_STT_LANG), 30000 };
    FEED_STEP(s, ocw_encode_stt_info, &si);
    CHECK(oca_model_stt_available(m));
    CHECK(m->stt_max_ms == 30000 && strcmp(m->stt_lang, "en-US") == 0);
    sc_drop(s);

    stt_say(s->cl, OCW_STT_MODE_PTT, 1, 1, 5);
    sc_step(s);
    uint32_t seg = sc_stt_read(s, OCW_STT_MODE_PTT, 1, 1);
    CHECK(seg != 0);
    sc_feed_heard(s, seg, 0, spoken_words(5));
    char *words = NULL;
    CHECK(oca_model_stt_take_words((oca_model *)m, 1, 0, &words));
    CHECK(words && strcmp(words, spoken_words(5)) == 0);
    free(words); words = NULL;
    CHECK(sc_count(s, OCW_MSG_SEND) == 0);

    /* Words for another conversation wait for it. */
    stt_say(s->cl, OCW_STT_MODE_PTT, 2, 1, 6);
    sc_step(s);
    seg = sc_stt_read(s, OCW_STT_MODE_PTT, 2, 1);
    uint32_t answered = m->stt_answered;
    sc_feed_heard(s, seg, 0, spoken_words(6));
    CHECK(m->stt_answered > answered);
    CHECK(!oca_model_stt_take_words((oca_model *)m, 1, 0, &words));
    CHECK(oca_model_stt_take_words((oca_model *)m, 2, 0, &words) && strcmp(words, spoken_words(6)) == 0);
    free(words); words = NULL;

    /* Free talk: each segment posted by the daemon, as the speaker. */
    stt_say(s->cl, OCW_STT_MODE_FREE, 1, 1, 7);
    stt_say(s->cl, OCW_STT_MODE_FREE, 1, 1, 8);
    sc_step(s);
    uint32_t s7 = sc_stt_read(s, OCW_STT_MODE_FREE, 1, 1), s8 = sc_stt_read(s, OCW_STT_MODE_FREE, 1, 1);
    CHECK(s7 != 0 && s8 != 0 && s7 != s8);
    sc_feed_msg(s, 401, 1, DANA, spoken_words(7));
    sc_feed_heard(s, s7, 401, spoken_words(7));
    sc_feed_msg(s, 402, 1, DANA, spoken_words(8));
    sc_feed_heard(s, s8, 402, spoken_words(8));
    CHECK(channel_has_body(m, 1, spoken_words(7)) && channel_has_body(m, 1, spoken_words(8)));
    CHECK(body_id(m, 1, spoken_words(8)) > body_id(m, 1, spoken_words(7)));
    CHECK(sc_count(s, OCW_MSG_SEND) == 0);         /* the client never sent them */
    {   /* ...and nothing waits for a composer: free talk's words are posted. */
        char *w = NULL;
        CHECK(!oca_model_stt_take_words((oca_model *)m, 1, 0, &w));
        free(w);
    }

    /* A refusal reaches the model as one, with its reason. */
    uint32_t errs = m->stt_error_seq;
    stt_say(s->cl, OCW_STT_MODE_PTT, 1, 3, 0);
    sc_step(s);
    seg = sc_stt_read(s, OCW_STT_MODE_PTT, 1, 3);
    uint8_t ctx[4] = { (uint8_t)(seg >> 24), (uint8_t)(seg >> 16), (uint8_t)(seg >> 8), (uint8_t)seg };
    ocw_error er = { OCW_ERR_STT_UNAVAILABLE, 0, { ctx, 4 }, ocw_slice_str("stub failure") };
    FEED_STEP(s, ocw_encode_error, &er);
    CHECK(m->stt_error_seq > errs);
    CHECK(m->stt_error_code == OCW_ERR_STT_UNAVAILABLE);

    /* The microphone has one owner: while dictation holds it, nothing else can
     * open it, and stopping gives it back. */
    setenv("OPENCHIME_DEV_AUDIO", "synthetic", 1);
    int derr = 0;
    ocvo_dictate *dict = ocvo_dictate_start_stepped(dict_send, s->cl, OCW_STT_MODE_FREE, 1, 0, NULL, m->stt_max_ms, &derr);
    CHECK(dict != NULL && derr == OCVO_DICTATE_OK);
    int aerr = 0;
    ocv_audio_dev *other = ocv_audio_capture_open(NULL, 48000, 1, &aerr);
    CHECK(other == NULL && aerr == OCV_AUDIO_BUSY);
    ocvo_dictate *second = ocvo_dictate_start_stepped(dict_send, s->cl, OCW_STT_MODE_PTT, 1, 0, NULL, m->stt_max_ms, &derr);
    CHECK(second == NULL && derr == OCVO_DICTATE_BUSY);
    ocvo_dictate_stop(dict, 0);
    other = ocv_audio_capture_open(NULL, 48000, 1, &aerr);
    CHECK(other != NULL);
    ocv_audio_close(other);
    unsetenv("OPENCHIME_DEV_AUDIO");
    sc_stop(s);
}

/* The AUTH the client presented on its newest connection: 1 if it was `method`
 * with `cred` (`len` bytes). */
static int sc_auth_is(stc *s, uint8_t method, const void *cred, size_t len) {
    ocw_rbuf p; ocw_auth a;
    return sc_read(s, OCW_MSG_AUTH, &p) && ocw_decode_auth(&p, &a) == OCW_OK && a.method == method &&
           a.credential.len == len && memcmp(a.credential.ptr, cred, len) == 0;
}

/* A stepped client that signs in with no credential: the session its store
 * holds, presented on the first connection. */
static stc *sc_resume(const char *store, ocp_secret *secret) {
    stc *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    ocw_framebuf_init(&s->fb);
    s->cl = oca_client_seam_start_stepped(NULL, "127.0.0.1", 7000, NULL, 0, store, secret, 1, NULL);
    CHECK(s->cl != NULL);
    if (!s->cl) { free(s); return NULL; }
    s->net = oca_client_net(s->cl);
    return s;
}

/* The session kept (ARCH-58): a sign-in's session lands in the credential
 * store, the pin not (a loopback daemon is accepted, not trusted); a relaunch
 * with no credential presents the stored session and is who it was; somebody
 * else signing in at the same address presents their own sign-in, not the
 * stored session, and theirs replaces it; and a relaunch is then them. */
static void test_session_persistence_frames(void) {
    mock_reset();
    ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    const char *sp = tpath("core_session_store.db");
    unlink_db(sp);
    const char *inst = "127.0.0.1:7000";
    static const uint8_t FAYE_TOK[OCW_SESSION_TOKEN_LEN] = { 0xfa, 0x7e };
    static const uint8_t GIL_TOK[OCW_SESSION_TOKEN_LEN] = { 0x91, 0x1 };

    stc *s = calloc(1, sizeof *s);
    if (!s) return;
    ocw_framebuf_init(&s->fb);
    s->cl = oca_client_seam_start_stepped(NULL, "127.0.0.1", 7000, &SC_SIGNIN, 0, sp, &sec, 1, NULL);
    s->net = oca_client_net(s->cl);
    sc_feed_signin(s, FAYE, OCW_ROLE_MEMBER, FAYE_TOK);
    sc_step(s);
    CHECK(sc_model(s)->authed && sc_model(s)->user_id == FAYE);
    CHECK(sc_auth_is(s, OCW_AUTH_OIDC, SC_SIGNIN.token, strlen(SC_SIGNIN.token)));
    sc_stop(s);                                 /* QUIT, not logout: the session stays */
    {
        oca_store *chk = oca_store_open(sp);
        CHECK(chk != NULL);
        if (chk) {
            uint8_t tok[OCW_SESSION_TOKEN_LEN], pin[OCN_TLS_FINGERPRINT_LEN];
            oca_store_set_secret(chk, &sec);
            CHECK(oca_store_load_session(chk, inst, tok, NULL, 0) == 1 && memcmp(tok, FAYE_TOK, sizeof tok) == 0);
            CHECK(oca_store_load_pin(chk, inst, pin) == 0);    /* loopback: accepted, not trusted */
            oca_store_close(chk);
        }
    }
    /* A relaunch with no credential rides in on the stored session, as faye. */
    s = sc_resume(sp, &sec);
    if (!s) return;
    sc_feed_signin(s, FAYE, OCW_ROLE_MEMBER, NULL);
    sc_step(s);
    CHECK(sc_auth_is(s, OCW_AUTH_SESSION, FAYE_TOK, sizeof FAYE_TOK));
    CHECK(sc_model(s)->authed && sc_model(s)->user_id == FAYE);
    sc_stop(s);
    /* gil signs in at the same address: his sign-in, not the stored session. */
    static const oca_signin_result GIL = { "local", "gils-verifier", "gils-sign-in", NULL };
    s = calloc(1, sizeof *s);
    if (!s) return;
    ocw_framebuf_init(&s->fb);
    s->cl = oca_client_seam_start_stepped(NULL, "127.0.0.1", 7000, &GIL, 0, sp, &sec, 1, NULL);
    s->net = oca_client_net(s->cl);
    sc_feed_signin(s, 5, OCW_ROLE_MEMBER, GIL_TOK);
    sc_step(s);
    CHECK(sc_auth_is(s, OCW_AUTH_OIDC, GIL.token, strlen(GIL.token)));
    CHECK(sc_model(s)->authed && sc_model(s)->user_id == 5);
    sc_stop(s);
    /* The session is his now, so a silent relaunch presents his. */
    s = sc_resume(sp, &sec);
    if (!s) return;
    sc_feed_signin(s, 5, OCW_ROLE_MEMBER, NULL);
    sc_step(s);
    CHECK(sc_auth_is(s, OCW_AUTH_SESSION, GIL_TOK, sizeof GIL_TOK));
    CHECK(sc_model(s)->user_id == 5 && sc_model(s)->user_id != FAYE);
    sc_stop(s);
    /* And faye, signing in again, is faye, her new session kept. */
    s = calloc(1, sizeof *s);
    if (!s) return;
    ocw_framebuf_init(&s->fb);
    s->cl = oca_client_seam_start_stepped(NULL, "127.0.0.1", 7000, &SC_SIGNIN, 0, sp, &sec, 1, NULL);
    s->net = oca_client_net(s->cl);
    sc_feed_signin(s, FAYE, OCW_ROLE_MEMBER, FAYE_TOK);
    sc_step(s);
    CHECK(sc_auth_is(s, OCW_AUTH_OIDC, SC_SIGNIN.token, strlen(SC_SIGNIN.token)));
    CHECK(sc_model(s)->user_id == FAYE);
    sc_stop(s);
    unlink_db(sp);
    mock_reset();
}

/* Auto-reconnect with the session (REQ-100/101): a dropped connection is
 * said as one, with the backoff's deadline; nothing is tried before it on the
 * held clock; past it, the client connects again and presents its session --
 * no sign-in -- with its history intact, asks for what it missed after the
 * newest message it holds, and sends on the recovered session. */
static void test_reconnect_frames(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    stc *s = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
    if (!s) { ocs_clock_release(); return; }
    const oca_model *m = sc_model(s);
    sc_feed_msg(s, 150, 1, FAYE, "before the restart");
    sc_step(s);
    CHECK(channel_has_body(m, 1, "before the restart"));
    sc_drop(s);

    /* The daemon goes: the connection drops, and a backoff starts. */
    oca_net_step_close(s->net);
    CHECK(sc_step(s) == 1);
    CHECK(!m->connected);
    CHECK(m->reconnect_at_ms > oca_model_now_ms());
    sc_step(s);
    CHECK(oca_net_step_connections(s->net) == 1);          /* nothing before the deadline */
    ocs_clock_advance(m->reconnect_at_ms - oca_model_now_ms());
    sc_feed_signin(s, FAYE, OCW_ROLE_MEMBER, NULL);
    sc_step(s);
    CHECK(oca_net_step_connections(s->net) == 2);
    CHECK(sc_auth_is(s, OCW_AUTH_SESSION, SC_SESSION, sizeof SC_SESSION));
    CHECK(m->connected && m->authed);
    CHECK(channel_has_body(m, 1, "before the restart"));
    {
        ocw_rbuf p; ocw_cursor cur[4]; uint16_t nc = 0;
        CHECK(sc_read(s, OCW_MSG_BACKFILL_REQUEST, &p) && ocw_decode_backfill_request(&p, cur, 4, &nc) == OCW_OK &&
              nc == 1 && cur[0].channel_id == 1 && cur[0].after_message_id == 150);
    }
    oca_client_send(s->cl, 1, "after the restart");
    sc_step(s);
    ocw_rbuf p; ocw_send snd;
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK && slice_is(snd.body, "after the restart"));
    sc_stop(s);
    ocs_clock_release();
}

/* The daemon gone in the middle of a post of two files, found out by a write that
 * fails, at each write there is: nothing is said to have failed or been sent,
 * the post goes again from its first file on the next connection, and is one
 * message. One for a file that cannot be read still fails. */
static void test_post_over_a_lost_write(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    const char *two[2] = { tpath("core_lw0.txt"), tpath("core_lw1.txt") };
    uint8_t b[1500];
    memset(b, 'w', sizeof b);
    CHECK(write_file(two[0], b, sizeof b) == 0 && write_file(two[1], b, 7) == 0);
    for (int at = 0; at < 5; at++) {
        stc *s = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
        if (!s) break;
        const oca_model *m = sc_model(s);
        uint8_t *got = NULL; size_t len = 0;
        ocw_rbuf p; ocw_send snd;
        sc_drop(s);
        if (at == 0) oca_net_step_gone(s->net);                     /* declaring the first */
        uint64_t tag = oca_client_post_files(s->cl, 1, 0, two, 2, "over a restart", 0);
        CHECK(tag != 0);
        if (at == 1 || at == 2) {
            ocw_upload_ready rd = { 91, 1000, 1000 };
            sc_step(s);
            CHECK(sc_count(s, OCW_MSG_UPLOAD_BEGIN) == 1);
            if (at == 2) {                                          /* its second part */
                FEED_STEP(s, ocw_encode_upload_ready, &rd);
                CHECK(sc_count(s, OCW_MSG_UPLOAD_CHUNK) == 1);
            }
            oca_net_step_gone(s->net);
            ocw_upload_ack ack = { 91, 1 };
            if (at == 1) FEED(s, ocw_encode_upload_ready, &rd);     /* its first */
            else         FEED(s, ocw_encode_upload_ack, &ack);
        }
        if (at >= 3) {
            CHECK(sc_serve_upload(s, 91, 1000, 2, NULL, 0, NULL, 0, NULL, &got, &len));
            free(got); got = NULL;
            ocw_upload_ready rd = { 92, 1000, 1000 };
            if (at == 4) {                                          /* the message itself */
                FEED_STEP(s, ocw_encode_upload_ready, &rd);
                CHECK(sc_count(s, OCW_MSG_UPLOAD_END) == 1);
            }
            oca_net_step_gone(s->net);
            ocw_upload_ok uok = { 92, 7, ocw_slice_str("") };
            if (at == 3) FEED(s, ocw_encode_upload_ready, &rd);     /* the second file */
            else         FEED(s, ocw_encode_upload_ok, &uok);
        }
        CHECK(sc_step(s) == 1);
        const oca_xfer_state *xs = oca_model_xfer(m, tag);
        CHECK(!m->connected && (!xs || xs->phase == 0));            /* lost, and the post neither sent nor failed */
        CHECK(sc_count(s, OCW_MSG_SEND) == 0);

        ocs_clock_advance(m->reconnect_at_ms - oca_model_now_ms());
        sc_drop(s);
        sc_feed_signin(s, FAYE, OCW_ROLE_MEMBER, NULL);
        char name[128] = "";
        CHECK(sc_serve_upload(s, 101, 1000, 2, name, sizeof name, NULL, 0, NULL, &got, &len) && len == sizeof b && !strcmp(name, "core_lw0.txt"));
        free(got); got = NULL;
        CHECK(sc_serve_upload(s, 102, 1000, 2, name, sizeof name, NULL, 0, NULL, &got, &len) && len == 7 && !strcmp(name, "core_lw1.txt"));
        free(got); got = NULL;
        CHECK(sc_count(s, OCW_MSG_SEND) == 1 && sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK &&
              snd.n_attach == 2 && snd.attach_ids[0] == 101 && snd.attach_ids[1] == 102 && slice_is(snd.body, "over a restart"));
        sc_ack(s, snd.idem, 1);
        xs = oca_model_xfer(m, tag);
        CHECK(xs && xs->phase == 1);
        sc_step(s);
        CHECK(sc_count(s, OCW_MSG_UPLOAD_BEGIN) == 0);              /* and nothing goes twice */
        sc_stop(s);
    }
    unlink(two[0]); unlink(two[1]);
    ocs_clock_release();
}

/* One post of each kind that a message carries (REQ-093), by `k`: its tag. */
#define POST_KINDS 6
static uint64_t post_a(stc *s, int k, const char *const *two) {
    uint8_t *v = malloc(900), *p = malloc(100);
    CHECK(v && p);
    if (!v || !p) { free(v); free(p); return 0; }
    memset(v, 'v', 900); memset(p, 'p', 100);
    if (k == 4) return oca_client_post_video(s->cl, 1, 0, v, 900, p, 100, 1000, 640, 360, "kept", 0);
    free(p);
    if (k == 3) return oca_client_post_audio_clip(s->cl, 1, 900, v, 900, 1000, "kept", 0);
    free(v);
    if (k == 0) return oca_client_post_files(s->cl, 1, 0, two, 2, "kept", 0);
    if (k == 1) return oca_client_post_files(s->cl, 1, 900, two, 1, "kept", 0);
    if (k == 2) return oca_client_post_snippet(s->cl, 1, 0, "T", "c", "int x;");
    return oca_client_upload(s->cl, 1, two[0]);
}

/* The daemon's side of it up to its message, which is read and not answered: 1 with its token and its first file's id. */
static int post_serve(stc *s, int k, uint64_t aid, uint8_t *idem, uint64_t *file) {
    uint8_t *got = NULL; size_t len = 0;
    ocw_rbuf p;
    const int ups = k == 0 || k == 4 ? 2 : 1;
    for (int u = 0; u < ups; u++) {
        if (!sc_serve_upload(s, aid + (uint64_t)u, 1000, 2, NULL, 0, NULL, 0, NULL, &got, &len)) return 0;
        free(got); got = NULL;
    }
    if (k >= 2 && k <= 4) {
        ocw_attach_media_ok mo = { aid + (uint64_t)ups - 1 };
        if (!sc_read(s, OCW_MSG_ATTACH_MEDIA_SET, &p)) return 0;
        FEED_STEP(s, ocw_encode_attach_media_ok, &mo);
    }
    if (k == 1 || k == 3) {
        ocw_send_reply sr;
        if (!sc_read(s, OCW_MSG_SEND_REPLY, &p) || ocw_decode_send_reply(&p, &sr) != OCW_OK || sr.parent_id != 900) return 0;
        memcpy(idem, sr.idem, OCW_IDEM_SIZE); *file = sr.attach_ids[0];
    } else {
        ocw_send snd;
        if (!sc_read(s, OCW_MSG_SEND, &p) || ocw_decode_send(&p, &snd) != OCW_OK) return 0;
        memcpy(idem, snd.idem, OCW_IDEM_SIZE); *file = snd.attach_ids[0];
    }
    return 1;
}

static int post_phase(const oca_model *m, uint64_t tag) {
    const oca_xfer_state *xs = oca_model_xfer(m, tag);
    return xs ? xs->phase : -1;
}

/* A post is sent when the daemon says it has the message, not when that is
 * written: other transfers go on meanwhile, and a connection that ends first
 * has the post go again on the next, ahead of those, under the same token. */
static void test_post_unacknowledged(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    const char *two[2] = { tpath("core_un0.txt"), tpath("core_un1.txt") };
    CHECK(write_file(two[0], (const uint8_t *)"first", 5) == 0 && write_file(two[1], (const uint8_t *)"second", 6) == 0);
    for (int k = 0; k < POST_KINDS; k++) {
        stc *s = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
        if (!s) break;
        const oca_model *m = sc_model(s);
        uint8_t idem[OCW_IDEM_SIZE], again[OCW_IDEM_SIZE], other[OCW_IDEM_SIZE];
        uint64_t file = 0;
        sc_drop(s);
        uint64_t tag = post_a(s, k, two), tag2 = oca_client_post_files(s->cl, 1, 0, two + 1, 1, "after", 0);
        CHECK(tag && tag2);
        CHECK(post_serve(s, k, 91, idem, &file));
        sc_step(s);
        CHECK(post_phase(m, tag) == 0 && m->media_posted_tag != tag);    /* written, and not called sent */
        CHECK(post_serve(s, 5, 95, other, &file) && memcmp(idem, other, sizeof idem) != 0);
        oca_client_cancel_transfer(s->cl, tag);                          /* too late to take back */
        sc_step(s);
        CHECK(post_phase(m, tag) == 0);
        sc_ack(s, other, 1);
        CHECK(post_phase(m, tag2) == 1 && post_phase(m, tag) == 0);      /* the later one answered first */
        uint64_t tag3 = oca_client_post_files(s->cl, 1, 0, two + 1, 1, "last", 0);
        sc_step(s);
        CHECK(sc_count(s, OCW_MSG_UPLOAD_BEGIN) == 1);                   /* one uploading as it ends */

        oca_net_step_close(s->net);
        CHECK(sc_step(s) == 1 && !m->connected && post_phase(m, tag) == 0);
        ocs_clock_advance(m->reconnect_at_ms - oca_model_now_ms());
        sc_drop(s);
        sc_feed_signin(s, FAYE, OCW_ROLE_MEMBER, NULL);
        CHECK(post_serve(s, k, 101, again, &file) && file >= 101);       /* its files anew */
        CHECK(memcmp(idem, again, sizeof idem) == 0);
        CHECK(post_phase(m, tag) == 0);
        sc_ack(s, again, 1);
        CHECK(post_phase(m, tag) == 1 && (k < 2 || k > 4 || m->media_posted_tag == tag));
        CHECK(post_serve(s, 5, 105, other, &file));
        sc_ack(s, other, 1);
        CHECK(post_phase(m, tag3) == 1);
        sc_step(s);
        CHECK(sc_count(s, OCW_MSG_UPLOAD_BEGIN) == 0 && sc_count(s, OCW_MSG_SEND) == 0 && sc_count(s, OCW_MSG_SEND_REPLY) == 0);
        sc_stop(s);
    }
    /* Two waiting as it ends go again in the order they went, and one never answered goes with the client. */
    stc *s = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
    if (s) {
        uint8_t a[OCW_IDEM_SIZE], b[OCW_IDEM_SIZE], c[OCW_IDEM_SIZE];
        uint64_t file = 0;
        sc_drop(s);
        CHECK(post_a(s, 0, two) && post_a(s, 1, two));
        CHECK(post_serve(s, 0, 91, a, &file) && post_serve(s, 1, 95, b, &file));
        oca_net_step_close(s->net);
        sc_step(s);
        ocs_clock_advance(sc_model(s)->reconnect_at_ms - oca_model_now_ms());
        sc_drop(s);
        sc_feed_signin(s, FAYE, OCW_ROLE_MEMBER, NULL);
        CHECK(post_serve(s, 0, 101, c, &file) && memcmp(a, c, sizeof a) == 0);
        CHECK(post_serve(s, 1, 105, c, &file) && memcmp(b, c, sizeof b) == 0);
        sc_stop(s);
    }
    unlink(two[0]); unlink(two[1]);
    ocs_clock_release();
}

/* A post whose message the daemon refuses has failed, with no file of its to
 * blame: it does not go again, and a transfer running meanwhile goes on. */
static void test_post_refused(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    static const uint16_t why[] = { OCW_ERR_CHANNEL_ARCHIVED, OCW_ERR_SEND_RATE_LIMITED, OCW_ERR_DLP_BLOCKED, OCW_ERR_UNKNOWN_ATTACHMENT };
    const char *two[2] = { tpath("core_rf0.txt"), tpath("core_rf1.txt") };
    CHECK(write_file(two[0], (const uint8_t *)"first", 5) == 0 && write_file(two[1], (const uint8_t *)"second", 6) == 0);
    for (int k = 0; k < POST_KINDS; k++) {
        stc *s = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
        if (!s) break;
        const oca_model *m = sc_model(s);
        uint8_t idem[OCW_IDEM_SIZE], other[OCW_IDEM_SIZE];
        uint64_t file = 0;
        sc_drop(s);
        uint64_t tag = post_a(s, k, two);
        CHECK(post_serve(s, k, 91, idem, &file));
        uint64_t tag2 = oca_client_post_files(s->cl, 1, 0, two + 1, 1, "after", 0);
        sc_step(s);
        uint32_t errs = m->error_seq;
        ocw_error er = { why[k % 4], 0, { idem, OCW_IDEM_SIZE }, ocw_slice_str("no") };
        FEED_STEP(s, ocw_encode_error, &er);
        const oca_xfer_state *xs = oca_model_xfer(m, tag);
        CHECK(xs && xs->phase == 2 && xs->file == (k == 0 ? 2 : 1) && m->media_posted_tag != tag);
        CHECK(m->error_seq == errs + 1 && m->last_error[0]);             /* and why is said, once */
        CHECK(post_serve(s, 5, 95, other, &file));
        sc_ack(s, other, 1);
        CHECK(post_phase(m, tag2) == 1);

        oca_net_step_close(s->net);
        sc_step(s);
        ocs_clock_advance(m->reconnect_at_ms - oca_model_now_ms());
        sc_drop(s);
        sc_feed_signin(s, FAYE, OCW_ROLE_MEMBER, NULL);
        sc_step(s);
        CHECK(m->connected && sc_count(s, OCW_MSG_UPLOAD_BEGIN) == 0 && post_phase(m, tag) == 2);
        sc_stop(s);
    }
    unlink(two[0]); unlink(two[1]);
    ocs_clock_release();
}

/* An upload the daemon refuses to begin, whatever its reason, has failed at
 * that file, and what waits behind it goes on; so has one it gave up on once
 * begun. A refusal of something else leaves it alone. */
static void test_upload_refused(void) {
    static const uint16_t why[] = { OCW_ERR_CHANNEL_ARCHIVED, OCW_ERR_NOT_A_MEMBER, OCW_ERR_UNKNOWN_CHANNEL, OCW_ERR_WORKSPACE_SENDER,
                                    OCW_ERR_FORBIDDEN, OCW_ERR_INTERNAL, OCW_ERR_MEDIA_INVALID, OCW_ERR_DEMO_LIMIT, OCW_ERR_STORAGE_FULL };
    const char *two[2] = { tpath("core_ub0.txt"), tpath("core_ub1.txt") };
    CHECK(write_file(two[0], (const uint8_t *)"first", 5) == 0 && write_file(two[1], (const uint8_t *)"second", 6) == 0);
    for (size_t k = 0; k <= sizeof why / sizeof why[0]; k++) {
        stc *s = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
        if (!s) break;
        const oca_model *m = sc_model(s);
        const int begun = k == sizeof why / sizeof why[0];
        uint8_t *got = NULL, idem[OCW_IDEM_SIZE]; size_t len = 0;
        uint64_t file = 0;
        sc_drop(s);
        uint64_t tag = oca_client_post_files(s->cl, 1, 0, two, 2, "two", 0), next = oca_client_post_files(s->cl, 1, 0, two, 1, "next", 0);
        CHECK(sc_serve_upload(s, 91, 1000, 2, NULL, 0, NULL, 0, NULL, &got, &len));
        free(got);
        sc_step(s);
        CHECK(sc_count(s, OCW_MSG_UPLOAD_BEGIN) == 1);
        sc_feed_refusal(s, OCW_ERR_CHANNEL_EXISTS, 0);              /* a channel's, not its */
        sc_feed_refusal(s, OCW_ERR_FORBIDDEN, 7);
        if (begun) {
            ocw_upload_ready rd = { 92, 1000, 1 };
            FEED_STEP(s, ocw_encode_upload_ready, &rd);
            sc_feed_refusal(s, OCW_ERR_FORBIDDEN, 92);              /* a conversation's of that number */
            sc_feed_refusal(s, OCW_ERR_INTERNAL, 0);
        }
        CHECK(post_phase(m, tag) == 0);
        sc_drop(s);
        sc_feed_refusal(s, begun ? OCW_ERR_INTERNAL : why[k], begun ? 92 : 0);
        const oca_xfer_state *xs = oca_model_xfer(m, tag);
        CHECK(xs && xs->phase == 2 && xs->file == 1);
        CHECK(post_serve(s, 5, 95, idem, &file));
        sc_ack(s, idem, 1);
        CHECK(post_phase(m, next) == 1 && post_phase(m, tag) == 2);
        sc_stop(s);
    }
    unlink(two[0]); unlink(two[1]);
}

/* Where a client resumes (ARCH-88, REQ-090): one that keeps no history
 * asks with no cursor, and the daemon resumes from its read position, which
 * the client moves by reading; whatever arrived while it was away is what that
 * brings. A client that has seen messages asks, on a reconnect, from the newest
 * it holds in each channel. */
static void test_cursor_resume_frames(void) {
    stc *c1 = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
    if (!c1) return;
    const oca_model *m = sc_model(c1);
    ocw_rbuf p; ocw_cursor cur[4]; uint16_t nc = 9;
    CHECK(sc_read(c1, OCW_MSG_BACKFILL_REQUEST, &p) && ocw_decode_backfill_request(&p, cur, 4, &nc) == OCW_OK && nc == 0);
    sc_feed_msg(c1, 160, 1, FAYE, "read before going away");
    sc_step(c1);
    oca_client_mark_read(c1->cl, 1);      /* advances the server-side cursor */
    sc_step(c1);
    ocw_client_ack ca;
    CHECK(sc_read(c1, OCW_MSG_CLIENT_ACK, &p) && ocw_decode_client_ack(&p, &ca) == OCW_OK &&
          ca.channel_id == 1 && ca.message_id == 160);
    CHECK(oca_model_channel((oca_model *)m, 1) && oca_model_channel((oca_model *)m, 1)->read_marker == 160);
    /* A reconnect asks from the newest it holds. */
    oca_net_step_close(c1->net);
    sc_step(c1);
    sc_drop(c1);
    sc_feed_signin(c1, FAYE, OCW_ROLE_MEMBER, NULL);
    oca_client_reconnect(c1->cl);
    sc_step(c1);
    CHECK(sc_read(c1, OCW_MSG_BACKFILL_REQUEST, &p) && ocw_decode_backfill_request(&p, cur, 4, &nc) == OCW_OK &&
          nc == 1 && cur[0].channel_id == 1 && cur[0].after_message_id == 160);
    sc_stop(c1);
    /* A cold client: no store, no cursor, nothing remembered -- and what the
     * daemon resumes it with is there. */
    stc *c2 = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
    if (!c2) return;
    CHECK(sc_read(c2, OCW_MSG_BACKFILL_REQUEST, &p) && ocw_decode_backfill_request(&p, cur, 4, &nc) == OCW_OK && nc == 0);
    sc_feed_msg(c2, 161, 1, 5, "arrived while away");
    sc_step(c2);
    CHECK(channel_has_body(sc_model(c2), 1, "arrived while away"));
    sc_stop(c2);
}

/* The count of unsent messages belongs to the CONNECTION that holds them
 * (REQ-102, ARCH-88): two clients are two workspaces, and each counts its own;
 * a send the daemon never acknowledged stays counted, and an acknowledged one
 * leaves nothing behind, on its own connection only. */
static void test_outbox_count_frames(void) {
    stc *w1 = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
    stc *w2 = sc_start_as(5, OCW_ROLE_MEMBER, NULL, NULL);
    CHECK(w1 != NULL && w2 != NULL);
    if (w1 && w2) {
        sc_drop(w2);
        oca_client_send(w1->cl, 999999, "nowhere to go");
        oca_client_send(w1->cl, 999999, "nor this one");
        oca_client_send(w2->cl, 999999, "the other workspace's own");
        sc_step(w1);
        sc_step(w2);
        CHECK(oca_client_outbox_pending(w1->cl) == 2);   /* two refused sends, held by w1 */
        CHECK(oca_client_outbox_pending(w2->cl) == 1);   /* one, held by w2 */
        sc_drop(w2);
        oca_client_send(w2->cl, 1, "this one is accepted");
        sc_step(w2);
        ocw_rbuf p; ocw_send snd;
        CHECK(sc_read(w2, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &snd) == OCW_OK);
        CHECK(oca_client_outbox_pending(w2->cl) == 2);
        ocw_send_ack ack; memset(&ack, 0, sizeof ack);
        memcpy(ack.idem, snd.idem, OCW_IDEM_SIZE);
        ack.channel_id = 1; ack.message_id = 170;
        sc_feed_msg(w2, 170, 1, 5, "this one is accepted");
        FEED_STEP(w2, ocw_encode_send_ack, &ack);
        CHECK(oca_client_outbox_pending(w2->cl) == 1);   /* just the refused one */
        CHECK(oca_client_outbox_pending(w1->cl) == 2);   /* w2's ack is not w1's */
    }
    sc_stop(w1);
    sc_stop(w2);
}

/* The offline outbox (REQ-102), in memory: a send out when the connection
 * went is sent again on the next, with the same idempotency token so the
 * daemon keeps one; one composed while offline waits and goes when the
 * connection is back. */
static void test_offline_outbox_frames(void) {
    stc *s = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
    if (!s) return;
    const oca_model *m = sc_model(s);
    sc_drop(s);
    ocw_rbuf p; ocw_send first, again;
    oca_client_send(s->cl, 1, "sent as the link went");
    sc_step(s);
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &first) == OCW_OK);
    uint8_t idem[OCW_IDEM_SIZE];
    memcpy(idem, first.idem, sizeof idem);
    oca_net_step_close(s->net);
    sc_step(s);
    CHECK(!m->connected);
    oca_client_send(s->cl, 1, "queued while offline");
    sc_step(s);
    CHECK(sc_count(s, OCW_MSG_SEND) == 0);            /* nothing goes while there is no connection */
    sc_feed_signin(s, FAYE, OCW_ROLE_MEMBER, NULL);
    oca_client_reconnect(s->cl);
    sc_step(s);
    CHECK(m->authed);
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &again) == OCW_OK &&
          slice_is(again.body, "sent as the link went") && memcmp(again.idem, idem, OCW_IDEM_SIZE) == 0);
    CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &again) == OCW_OK && slice_is(again.body, "queued while offline"));
    CHECK(oca_client_outbox_pending(s->cl) == 2);
    sc_stop(s);
}

/* Drop the connection and sign in on the next, with nothing read from before. */
static void sc_again(stc *s) {
    oca_net_step_close(s->net);
    sc_step(s);
    CHECK(!sc_model(s)->connected);
    ocs_clock_advance(sc_model(s)->reconnect_at_ms - oca_model_now_ms());
    sc_drop(s);
    sc_feed_signin(s, FAYE, OCW_ROLE_MEMBER, NULL);
    sc_step(s);
    CHECK(sc_model(s)->authed);
}

/* What the outbox keeps (REQ-102): a message, a reply and a poll, each counted
 * until the daemon has it, and each written again whole on the next connection
 * under its own token, in the order they went. */
static void test_outbox_kinds(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    stc *s = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
    if (!s) { ocs_clock_release(); return; }
    sc_drop(s);
    const char *opts[2] = { "tea", "coffee" };
    uint8_t idem[4][OCW_IDEM_SIZE];
    oca_client_reply(s->cl, 1, 900, "a reply", 1);
    CHECK(oca_client_post_poll(s->cl, 1, 0, "which?", opts, 2, OCW_POLL_MULTI, 77) == 0);
    oca_client_send(s->cl, 1, "a message");
    oca_client_reply(s->cl, 1, 901, "another", 0);
    sc_step(s);
    CHECK(oca_client_outbox_pending(s->cl) == 4);
    static const uint16_t order[4] = { OCW_MSG_SEND_REPLY, OCW_MSG_POST_POLL, OCW_MSG_SEND, OCW_MSG_SEND_REPLY };
    for (int go = 0; go < 2; go++) {
        int at = 0;
        sc_pull(s);
        for (int i = 0; i < s->n_fr; i++) {
            uint16_t t = (uint16_t)frame_type(s->fr[i], s->frn[i]);
            if (t == OCW_MSG_SEND || t == OCW_MSG_SEND_REPLY || t == OCW_MSG_POST_POLL) { CHECK(at < 4 && t == order[at]); at++; }
        }
        CHECK(at == 4);
        ocw_rbuf p; ocw_send_reply sr; ocw_post_poll pp; ocw_send sd;
        uint8_t now[4][OCW_IDEM_SIZE];
        CHECK(sc_read(s, OCW_MSG_SEND_REPLY, &p) && ocw_decode_send_reply(&p, &sr) == OCW_OK && sr.channel_id == 1 && sr.parent_id == 900 &&
              sr.also_channel == 1 && sr.n_attach == 0 && slice_is(sr.body, "a reply"));
        memcpy(now[0], sr.idem, OCW_IDEM_SIZE);
        CHECK(sc_read(s, OCW_MSG_POST_POLL, &p) && ocw_decode_post_poll(&p, &pp) == OCW_OK && pp.channel_id == 1 && pp.parent_id == 0 &&
              slice_is(pp.question, "which?") && pp.n_options == 2 && slice_is(pp.options[0], "tea") && slice_is(pp.options[1], "coffee") &&
              pp.flags == OCW_POLL_MULTI && pp.close_at_ms == 77);
        memcpy(now[1], pp.idem, OCW_IDEM_SIZE);
        CHECK(sc_read(s, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &sd) == OCW_OK && slice_is(sd.body, "a message"));
        memcpy(now[2], sd.idem, OCW_IDEM_SIZE);
        CHECK(sc_read(s, OCW_MSG_SEND_REPLY, &p) && ocw_decode_send_reply(&p, &sr) == OCW_OK && sr.parent_id == 901 && sr.also_channel == 0 &&
              slice_is(sr.body, "another"));
        memcpy(now[3], sr.idem, OCW_IDEM_SIZE);
        if (go == 0) {
            memcpy(idem, now, sizeof idem);
            for (int a = 0; a < 4; a++) for (int b = 0; b < a; b++) CHECK(memcmp(idem[a], idem[b], OCW_IDEM_SIZE) != 0);
            sc_again(s);
        } else CHECK(memcmp(idem, now, sizeof idem) == 0);
    }
    for (int k = 0; k < 4; k++) {
        CHECK(oca_client_outbox_pending(s->cl) == 4 - k);
        sc_ack(s, idem[k], 1);
    }
    CHECK(oca_client_outbox_pending(s->cl) == 0);
    sc_again(s);
    CHECK(sc_count(s, OCW_MSG_SEND) == 0 && sc_count(s, OCW_MSG_SEND_REPLY) == 0 && sc_count(s, OCW_MSG_POST_POLL) == 0);
    sc_stop(s);
    ocs_clock_release();
}

/* A message, reply or poll refused for good leaves the outbox: said once, not
 * sent again, and a written one's text kept with where it was written. Past the
 * rate, or on the daemon's own fault, it stays and goes on the next connection.
 * None of it is about the transfer running meanwhile. */
static void test_outbox_refused(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    static const struct { uint16_t code; int stays; } why[] = {
        { OCW_ERR_CHANNEL_ARCHIVED, 0 }, { OCW_ERR_UNKNOWN_MESSAGE, 0 }, { OCW_ERR_NOT_A_MEMBER, 0 }, { OCW_ERR_FORBIDDEN, 0 },
        { OCW_ERR_DLP_BLOCKED, 0 }, { OCW_ERR_SEND_RATE_LIMITED, 1 }, { OCW_ERR_INTERNAL, 1 },
    };
    static const uint16_t kind[3] = { OCW_MSG_SEND, OCW_MSG_SEND_REPLY, OCW_MSG_POST_POLL };
    const char *copy = tpath("core_ob.mp4");
    const char *opts[2] = { "tea", "coffee" };
    for (size_t w = 0; w < sizeof why / sizeof why[0]; w++)
        for (int k = 0; k < 3; k++) {
            stc *s = sc_start_as(FAYE, OCW_ROLE_MEMBER, NULL, NULL);
            if (!s) break;
            const oca_model *m = sc_model(s);
            sc_drop(s);
            oca_client_export(s->cl, 700, copy);                     /* a transfer running */
            if (k == 0) oca_client_send(s->cl, 1, "said");
            else if (k == 1) oca_client_reply(s->cl, 1, 900, "said", 0);
            else CHECK(oca_client_post_poll(s->cl, 1, 0, "said", opts, 2, 0, 0) == 0);
            sc_step(s);
            ocw_rbuf p; ocw_send sd; ocw_send_reply sr; ocw_post_poll pp;
            uint8_t idem[OCW_IDEM_SIZE];
            memset(idem, 0, sizeof idem);
            CHECK(sc_read(s, kind[k], &p));
            if (k == 0 && ocw_decode_send(&p, &sd) == OCW_OK) memcpy(idem, sd.idem, sizeof idem);
            if (k == 1 && ocw_decode_send_reply(&p, &sr) == OCW_OK) memcpy(idem, sr.idem, sizeof idem);
            if (k == 2 && ocw_decode_post_poll(&p, &pp) == OCW_OK) memcpy(idem, pp.idem, sizeof idem);
            uint32_t errs = m->error_seq, refused = m->refused_seq;
            ocw_error er = { why[w].code, 0, { idem, OCW_IDEM_SIZE }, ocw_slice_str("no") };
            FEED_STEP(s, ocw_encode_error, &er);
            CHECK(m->error_seq == errs + 1 && m->last_error[0] && m->last_error_code == why[w].code);
            CHECK(post_phase(m, OCA_EXPORT_TAG(700)) == 0);                    /* the transfer goes on */
            CHECK(oca_client_outbox_pending(s->cl) == why[w].stays);
            CHECK(m->refused_seq == refused + (why[w].stays ? 0 : 1));
            if (!why[w].stays && k < 2)
                CHECK(m->refused_channel == 1 && m->refused_thread == (k ? 900u : 0u) && m->refused_text && !strcmp(m->refused_text, "said"));
            if (!why[w].stays && k == 2) CHECK(m->refused_channel == 0 && !m->refused_text);
            sc_again(s);
            CHECK(sc_count(s, kind[k]) == why[w].stays);
            sc_stop(s);
        }
    ocs_clock_release();
}

/* ---- signing in, and whom to trust ------------------------------------------ */

static void count_book_cb(void *ctx, const char *workspace, const char *label,
                          const char *username, uint64_t last) {
    (void)workspace; (void)label; (void)username; (void)last;
    (*(int *)ctx)++;
}

/* Whether `page` shows `text` as a page escapes it (', ", <, >, &). */
static int html_has_text(const char *page, const char *text) {
    char esc[1024];
    size_t o = 0;
    for (const char *t = text; *t && o + 7 < sizeof esc; t++) {
        const char *e = *t == '<' ? "&lt;" : *t == '>' ? "&gt;" : *t == '&' ? "&amp;"
                      : *t == '"' ? "&quot;" : *t == '\'' ? "&#39;" : NULL;
        if (e) { memcpy(esc + o, e, strlen(e)); o += strlen(e); } else esc[o++] = *t;
    }
    esc[o] = '\0';
    return text[0] && strstr(page, esc) != NULL;
}

static void fp_hex(const uint8_t *b, size_t n, char *out, size_t cap) {
    size_t at = 0;
    /* at + 2 chars + the NUL: `at + 3 < cap` drops the last byte and yields 62
     * hex digits, which is not a fingerprint and is refused -- as it should be. */
    for (size_t i = 0; i < n && at + 3 <= cap; i++)
        at += (size_t)snprintf(out + at, cap - at, "%02x", b[i]);
}

/* `der` is the certificate whose SHA-256 is `want` (hex). */
static int der_is(const uint8_t *der, size_t len, const char *want) {
    unsigned char h[32]; char hex[65];
    if (!len || mbedtls_sha256(der, len, h, 0) != 0) return 0;
    fp_hex(h, sizeof h, hex, sizeof hex);
    return strcmp(hex, want) == 0;
}

/* A certificate as a test presents it on a stepped connection: some bytes for
 * the certificate, and its fingerprint, their SHA-256. */
typedef struct { uint8_t der[64]; uint8_t fp[32]; char hex[65]; } shown_cert;
static void cert_make(shown_cert *c, uint8_t seed) {
    for (size_t i = 0; i < sizeof c->der; i++) c->der[i] = (uint8_t)(seed + i * 7);
    mbedtls_sha256(c->der, sizeof c->der, c->fp, 0);
    fp_hex(c->fp, sizeof c->fp, c->hex, sizeof c->hex);
}

/* A stepped client as a frontend starts one, `result` the sign-in to present
 * or NULL; nothing fed yet. */
static stc *sc_new(const char *ws, const char *host, const oca_signin_result *result, int device,
                   const char *store, ocp_secret *secret, int remember, const char *published) {
    stc *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    ocw_framebuf_init(&s->fb);
    s->cl = oca_client_seam_start_stepped(ws, host, 7000, result, device, store, secret, remember, published);
    CHECK(s->cl != NULL);
    if (!s->cl) { free(s); return NULL; }
    s->net = oca_client_net(s->cl);
    return s;
}

/* WELCOME and an AUTH_CHALLENGE offering the central relay alone: a workspace
 * that takes no passwords. */
static void sc_feed_hello_relay(stc *s) {
    ocw_wbuf w; ocw_wbuf_init(&w, g_feed, sizeof g_feed);
    ocw_welcome wel = { OCW_PROTOCOL_VERSION, 1000 };
    sc_feed_frame(s, ocw_encode_welcome(&w, &wel) == OCW_OK ? w.len : 0);
    ocw_auth_challenge ch;
    memset(&ch, 0, sizeof ch);
    ch.n_sources = 1;
    ch.sources[0].id = ocw_slice_str("relay");
    ch.sources[0].kind = OCW_SOURCE_RELAY;
    ch.sources[0].label = ocw_slice_str("Sign in with your browser");
    FEED(s, ocw_encode_auth_challenge, &ch);
}

#define AUTHORIZE_URL "https://central.example/v1/workspace/oidc/authorize?workspace=ws_browser_test&nonce=n1"

static size_t b64url_of(const uint8_t *in, size_t n, char *out) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        out[o++] = T[(v >> 18) & 63]; out[o++] = T[(v >> 12) & 63];
        if (i + 1 < n) out[o++] = T[(v >> 6) & 63];
        if (i + 2 < n) out[o++] = T[v & 63];
    }
    out[o] = '\0';
    return o;
}

/* A browser sign-in begun: the daemon's answer to AUTH_BEGIN fed, the client
 * stepped, and what it asked with read -- the source, where the browser is to
 * come back (`cb`, the path and query the listener answers) and the challenge. */
static int sc_browser_begin(stc *s, char *cb, size_t cap, char *host, size_t hcap, char *challenge, size_t ccap) {
    sc_feed_hello_relay(s);
    ocw_auth_redirect ar = { ocw_slice_str(AUTHORIZE_URL) };
    FEED(s, ocw_encode_auth_redirect, &ar);
    sc_step(s);
    ocw_rbuf p; ocw_auth_begin ab;
    if (!sc_read(s, OCW_MSG_AUTH_BEGIN, &p) || ocw_decode_auth_begin(&p, &ab) != OCW_OK || !slice_is(ab.source, "relay"))
        return 0;
    char redirect[256];
    snprintf(redirect, sizeof redirect, "%.*s", (int)ab.redirect_uri.len, (const char *)ab.redirect_uri.ptr);
    snprintf(challenge, ccap, "%.*s", (int)ab.challenge.len, (const char *)ab.challenge.ptr);
    if (strncmp(redirect, "http://", 7) != 0) return 0;
    const char *path = strchr(redirect + 7, '/');
    if (!path) return 0;
    snprintf(host, hcap, "%.*s", (int)(path - redirect - 7), redirect + 7);
    snprintf(cb, cap, "%s", path);
    return 1;
}

/* The browser coming back to the client's listener with `query`. */
static int sc_browser_back(stc *s, const char *cb, const char *host, const char *query) {
    char req[1024];
    int n = snprintf(req, sizeof req, "GET %s?%s HTTP/1.1\r\nHost: %s\r\n\r\n", cb, query, host);
    return oca_net_step_browser(s->net, req, (size_t)n);
}

/* Finding a workspace (lookup.h), its steps this test's own. */
typedef struct {
    char               order[8];       /* 'r' and 'p' as each step ran */
    oca_resolve_status answer;
    int                sources, saw_cancel, trusted;
    char               fp[96];         /* the published fingerprint the probe was given */
    oca_lookup        *give_up;        /* let go of by the owner during the first step, or NULL */
} lk_steps;

static oca_resolve_status lk_resolve(void *ctx, const char *ws, oca_endpoint *out, oca_cancel *cancel) {
    lk_steps *k = ctx;
    strcat(k->order, "r");
    CHECK(strcmp(ws, "acme.example") == 0 && !oca_cancelled(cancel));
    snprintf(out->host, sizeof out->host, "chat.acme.example");
    out->port = 8443;
    snprintf(out->fingerprint, sizeof out->fingerprint, "ab12");
    if (k->give_up) { oca_lookup_end(k->give_up); k->saw_cancel = oca_cancelled(cancel); }
    return k->answer;
}

static int lk_probe(void *ctx, const oca_endpoint *ep, const unsigned char *trusted_fp, oca_signin_source *out, int max,
                    oca_cert_seen *seen, oca_cancel *cancel) {
    lk_steps *k = ctx;
    (void)seen; (void)cancel;
    strcat(k->order, "p");
    CHECK(strcmp(ep->host, "chat.acme.example") == 0 && ep->port == 8443 && max == OCA_LOOKUP_SOURCES);
    snprintf(k->fp, sizeof k->fp, "%s", ep->fingerprint);
    k->trusted = trusted_fp ? trusted_fp[0] : -1;
    if (k->sources > 0) snprintf(out[0].id, sizeof out[0].id, "local");
    return k->sources;
}

/* A lookup finds the server, then asks it how it signs people in, with the
 * fingerprint the workspace published and the one the person trusted. It is
 * not done until both have answered, however that went; with no server, or
 * asked only for one, nobody is probed; and one given up on asks nothing more. */
static void test_lookup(void) {
    unsigned char fp[32] = { 7 };
    lk_steps k = { .answer = OCA_RESOLVE_OK, .sources = 1 };
    oca_lookup_steps steps = { lk_resolve, lk_probe, &k };
    oca_lookup *l = oca_lookup_seam_start("acme.example", 1, fp, &steps);
    CHECK(l && !oca_lookup_done(l));
    oca_lookup_seam_run(l);
    const oca_lookup_result *r = oca_lookup_done(l);
    CHECK(r && r->status == OCA_RESOLVE_OK && r->n == 1 && strcmp(r->src[0].id, "local") == 0);
    CHECK(r && strcmp(r->ep.host, "chat.acme.example") == 0 && r->ep.port == 8443);
    CHECK(strcmp(k.order, "rp") == 0 && strcmp(k.fp, "ab12") == 0 && k.trusted == 7);
    oca_lookup_end(l);
    /* Each way the server's answer can go is told as it came. */
    static const int ENDS[] = { OCA_PROBE_UNREACHABLE, OCA_PROBE_VERSION, OCA_PROBE_UNTRUSTED, OCA_PROBE_UNPUBLISHED };
    for (size_t i = 0; i < sizeof ENDS / sizeof ENDS[0]; i++) {
        k = (lk_steps){ .answer = OCA_RESOLVE_OK, .sources = ENDS[i] };
        l = oca_lookup_seam_start("acme.example", 1, NULL, &steps);
        oca_lookup_seam_run(l);
        r = oca_lookup_done(l);
        CHECK(r && r->n == ENDS[i] && k.trusted == -1);
        oca_lookup_end(l);
    }
    /* No server found, or only that asked for: the probe is not made. */
    k = (lk_steps){ .answer = OCA_RESOLVE_NOT_FOUND, .sources = 1 };
    l = oca_lookup_seam_start("acme.example", 1, NULL, &steps);
    oca_lookup_seam_run(l);
    r = oca_lookup_done(l);
    CHECK(r && r->status == OCA_RESOLVE_NOT_FOUND && strcmp(k.order, "r") == 0);
    oca_lookup_end(l);
    k = (lk_steps){ .answer = OCA_RESOLVE_OK, .sources = 1 };
    l = oca_lookup_seam_start("acme.example", 0, NULL, &steps);
    oca_lookup_seam_run(l);
    r = oca_lookup_done(l);
    CHECK(r && r->status == OCA_RESOLVE_OK && r->n == 0 && strcmp(k.order, "r") == 0);
    oca_lookup_end(l);
    /* Given up while the first step waits: it is told, and the server is never
     * asked. Nothing of it is left to the one who gave up. */
    k = (lk_steps){ .answer = OCA_RESOLVE_OK, .sources = 1 };
    l = oca_lookup_seam_start("acme.example", 1, NULL, &steps);
    k.give_up = l;
    oca_lookup_seam_run(l);
    CHECK(k.saw_cancel && strcmp(k.order, "r") == 0);
}

/* A browser sign-in (AUTH.md §8.1, §8.2), the listener's requests
 * handed to it directly. Before anyone types anything a probe reads how the
 * workspace signs people in; with no password the client asks the daemon for
 * the URL, hands it to the frontend as it came, and waits; the browser comes
 * back with a token to the listener's secret path, and the client connects
 * again and presents it with the verifier its challenge was made from; the
 * tab is answered only when the daemon has answered. The credential entry is
 * filed under the workspace as named, a legacy entry moved to it; a session
 * that is not any more is said as signed out; Remember-me off keeps nothing;
 * a refusal is told to the client and the tab in the same words; and the
 * person may give up. */
static void test_browser_signin(void) {
    char cb[256], host[64], challenge[64], page[4096];
    /* The probe: one source, the relay, with a label for its button. */
    {
        uint8_t ans[512]; size_t an = 0;
        ocw_wbuf w; ocw_wbuf_init(&w, ans, sizeof ans);
        ocw_welcome wel = { OCW_PROTOCOL_VERSION, 1000 };
        CHECK(ocw_encode_welcome(&w, &wel) == OCW_OK);
        an = w.len;
        ocw_auth_challenge ch; memset(&ch, 0, sizeof ch);
        ch.n_sources = 1; ch.sources[0].id = ocw_slice_str("relay"); ch.sources[0].kind = OCW_SOURCE_RELAY;
        ch.sources[0].label = ocw_slice_str("Sign in with your browser");
        ocw_wbuf_init(&w, ans + an, sizeof ans - an);
        CHECK(ocw_encode_auth_challenge(&w, OCW_PROTOCOL_VERSION, &ch) == OCW_OK);
        an += w.len;
        oca_signin_source src[8];
        int n = oca_net_probe_read(ans, an, src, 8);
        CHECK(n == 1);
        CHECK(n == 1 && src[0].kind == OCW_SOURCE_RELAY && strcmp(src[0].id, "relay") == 0);
        CHECK(n == 1 && src[0].label[0] != '\0');   /* a label to show on its button */
        CHECK(oca_net_probe(NULL, "127.0.0.1", 1, src, 8) == OCA_PROBE_UNREACHABLE);
    }
    /* No password given: the URL to the frontend, and the client waits. */
    {
        stc *s = sc_new(NULL, "127.0.0.1", NULL, 0, NULL, NULL, 1, NULL);
        if (!s) return;
        const oca_model *m = sc_model(s);
        CHECK(sc_browser_begin(s, cb, sizeof cb, host, sizeof host, challenge, sizeof challenge));
        CHECK(strcmp(m->signin_url, AUTHORIZE_URL) == 0);
        CHECK(m->signin_seq == 1 && !m->authed);
        CHECK(sc_step(s) == 1 && oca_net_step_connections(s->net) == 1);   /* waiting, not connecting */
        /* The browser comes back; the client connects again and presents it. */
        CHECK(sc_browser_back(s, cb, host, "token=the-relays-token") == 1);
        sc_feed_signin(s, DANA, OCW_ROLE_OWNER, SC_SESSION);
        sc_step(s);
        ocw_rbuf p; ocw_auth a;
        CHECK(sc_read(s, OCW_MSG_AUTH, &p) && ocw_decode_auth(&p, &a) == OCW_OK && a.method == OCW_AUTH_OIDC &&
              slice_is(a.source, "relay") && slice_is(a.credential, "the-relays-token"));
        {   /* The verifier is the one the challenge was made from (RFC 7636). */
            uint8_t h[32]; char want[64];
            mbedtls_sha256(a.proof.ptr, a.proof.len, h, 0);
            b64url_of(h, sizeof h, want);
            CHECK(strcmp(want, challenge) == 0);
        }
        /* The tab was answered after the daemon accepted the token. */
        oca_net_step_page(s->net, page, sizeof page);
        CHECK(oc_test_page_result(page, "signed-in"));
        CHECK(m->authed && m->user_id != 0);
        CHECK(m->signin_url[0] == '\0');
        /* Anything else at the listener is not found, and changes nothing. */
        sc_stop(s);
    }
    /* Filed under the workspace as NAMED: a legacy entry, under the address, is
     * found by one that names the workspace, moved, and its session presented. */
    {
        mock_reset();
        ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
        const char *legacy = "127.0.0.1:7000";
        stc *old = sc_new(NULL, "127.0.0.1", NULL, 0, "ignored", &sec, 1, NULL);
        if (!old) return;
        CHECK(sc_browser_begin(old, cb, sizeof cb, host, sizeof host, challenge, sizeof challenge));
        CHECK(oca_net_step_sni(old->net)[0] == '\0');            /* an address is never named */
        CHECK(sc_browser_back(old, cb, host, "token=t-legacy") == 1);
        sc_feed_signin(old, DANA, OCW_ROLE_OWNER, SC_SESSION);
        sc_step(old);
        CHECK(sc_model(old)->authed);
        sc_stop(old);
        CHECK(mock_len_of(legacy) > 0);
        stc *named = sc_new("acme.openchime.test", "127.0.0.1", NULL, 0, "ignored", &sec, 1, NULL);
        if (!named) return;
        sc_feed_signin(named, DANA, OCW_ROLE_OWNER, NULL);
        sc_step(named);
        CHECK(sc_model(named)->authed && sc_model(named)->user_id != 0);
        CHECK(sc_auth_is(named, OCW_AUTH_SESSION, SC_SESSION, sizeof SC_SESSION));
        CHECK(sc_model(named)->signin_seq == 0);                    /* the session, not the browser */
        /* The handshake names the WORKSPACE, though the connection goes to an
         * address -- which is what lets a shared front door find its daemon. */
        CHECK(strcmp(oca_net_step_sni(named->net), "acme.openchime.test") == 0);
        sc_stop(named);
        CHECK(mock_len_of("acme.openchime.test") > 0);
        CHECK(mock_len_of(legacy) == 0);                            /* moved, not copied */
        mock_reset();
    }
    /* A session that was good and is not any more, with nothing to try
     * instead: signed out, the dead token dropped, no browser opened unasked. */
    {
        mock_reset();
        ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
        const char *KEY = "expired.openchime.test";
        stc *c = sc_new(KEY, "127.0.0.1", NULL, 0, "ignored", &sec, 1, NULL);
        if (!c) return;
        CHECK(sc_browser_begin(c, cb, sizeof cb, host, sizeof host, challenge, sizeof challenge));
        CHECK(sc_browser_back(c, cb, host, "token=t-expired") == 1);
        sc_feed_signin(c, DANA, OCW_ROLE_OWNER, SC_SESSION);
        sc_step(c);
        CHECK(sc_model(c)->authed);
        CHECK(!sc_model(c)->signed_out);
        sc_stop(c);
        stc *back = sc_new(KEY, "127.0.0.1", NULL, 0, "ignored", &sec, 1, NULL);
        if (!back) return;
        sc_feed_hello(back);
        sc_feed_error(back, OCW_ERR_AUTH_INVALID_TOKEN);
        CHECK(sc_step(back) == 0);
        CHECK(sc_auth_is(back, OCW_AUTH_SESSION, SC_SESSION, sizeof SC_SESSION));
        CHECK(sc_model(back)->signed_out);
        CHECK(!sc_model(back)->authed);
        CHECK(sc_model(back)->signin_seq == 0);   /* it did not start a browser sign-in unasked */
        sc_stop(back);
        oca_store *chk = oca_store_open("ignored");
        if (chk) {
            oca_store_set_secret(chk, &sec);
            uint8_t tok[OCW_SESSION_TOKEN_LEN], pin[OCN_TLS_FINGERPRINT_LEN];
            CHECK(oca_store_load_session(chk, KEY, tok, NULL, 0) == 0);
            CHECK(oca_store_load_pin(chk, KEY, pin) == 0);         /* nothing trusted by default */
            oca_store_close(chk);
        }
        mock_reset();
    }
    /* Remember-me off leaves nothing of the SESSION behind, and nothing is
     * trusted by default either. */
    {
        mock_reset();
        ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
        stc *c = sc_new("forgetful.openchime.test", "127.0.0.1", NULL, 0, "ignored", &sec, 0, NULL);
        if (!c) return;
        CHECK(sc_browser_begin(c, cb, sizeof cb, host, sizeof host, challenge, sizeof challenge));
        CHECK(sc_browser_back(c, cb, host, "token=t-forgetful") == 1);
        sc_feed_signin(c, DANA, OCW_ROLE_OWNER, SC_SESSION);
        sc_step(c);
        CHECK(sc_model(c)->authed);
        sc_stop(c);
        oca_store *chk = oca_store_open("ignored");
        CHECK(chk != NULL);
        if (chk) {
            oca_store_set_secret(chk, &sec);
            uint8_t tok[OCW_SESSION_TOKEN_LEN], pin[OCN_TLS_FINGERPRINT_LEN];
            char who[64];
            CHECK(oca_store_load_pin(chk, "forgetful.openchime.test", pin) == 0);
            CHECK(oca_store_load_session(chk, "forgetful.openchime.test", tok, NULL, 0) == 0);
            CHECK(oca_store_session_user(chk, "forgetful.openchime.test", who, sizeof who) == 0);
            oca_store_close(chk);
        }
        int listed = 0;   /* not in the switcher either: a pin is not a book entry */
        {
            oca_store *bk = oca_store_open("ignored");
            if (bk) { oca_store_set_secret(bk, &sec); oca_store_workspace_each(bk, count_book_cb, &listed); oca_store_close(bk); }
        }
        CHECK(listed == 0);
        mock_reset();
    }
    /* A token the daemon will not take for this client's verifier: refused, as
     * what it is. */
    {
        stc *c = sc_new(NULL, "127.0.0.1", NULL, 0, NULL, NULL, 1, NULL);
        if (!c) return;
        CHECK(sc_browser_begin(c, cb, sizeof cb, host, sizeof host, challenge, sizeof challenge));
        CHECK(sc_browser_back(c, cb, host, "token=minted-for-another") == 1);
        sc_feed_hello_relay(c);
        sc_feed_error(c, OCW_ERR_AUTH_INVALID_TOKEN);
        CHECK(sc_step(c) == 0);
        CHECK(sc_model(c)->last_error[0] != '\0');
        CHECK(sc_model(c)->last_error_kind == OCA_CERR_AUTH &&
              sc_model(c)->last_error_code == OCW_ERR_AUTH_INVALID_TOKEN && !sc_model(c)->authed);
        sc_stop(c);
    }
    /* Somebody the workspace did not name: told so in words, and the tab not
     * told it is signed in but the same words. */
    {
        stc *c = sc_new(NULL, "127.0.0.1", NULL, 0, NULL, NULL, 1, NULL);
        if (!c) return;
        CHECK(sc_browser_begin(c, cb, sizeof cb, host, sizeof host, challenge, sizeof challenge));
        /* A request for anything else at the listener: not found, and still waiting. */
        char other[256];
        int on = snprintf(other, sizeof other, "GET /favicon.ico HTTP/1.1\r\nHost: %s\r\n\r\n", host);
        CHECK(oca_net_step_browser(c->net, other, (size_t)on) == 0);
        oca_net_step_page(c->net, page, sizeof page);
        CHECK(strncmp(page, "HTTP/1.1 404", 12) == 0);   /* contract: HTTP's status line */
        CHECK(sc_browser_back(c, cb, host, "token=a-stranger") == 1);
        sc_feed_hello_relay(c);
        sc_feed_error(c, OCW_ERR_AUTH_NOT_ALLOWED);
        CHECK(sc_step(c) == 0);
        oca_net_step_page(c->net, page, sizeof page);
        CHECK(oc_test_page_result(page, "refused") && !oc_test_page_result(page, "signed-in"));
        CHECK(sc_model(c)->last_error[0] != '\0');
        CHECK(sc_model(c)->last_error_kind == OCA_CERR_AUTH &&
              sc_model(c)->last_error_code == OCW_ERR_AUTH_NOT_ALLOWED);
        CHECK(html_has_text(page, sc_model(c)->last_error));
        sc_stop(c);
    }
    /* The person gives up. */
    {
        stc *c = sc_new(NULL, "127.0.0.1", NULL, 0, NULL, NULL, 1, NULL);
        if (!c) return;
        CHECK(sc_browser_begin(c, cb, sizeof cb, host, sizeof host, challenge, sizeof challenge));
        oca_client_cancel_signin(c->cl);
        CHECK(sc_step(c) == 0);
        CHECK(sc_model(c)->last_error[0] != '\0');
        CHECK(sc_model(c)->last_error_kind == OCA_CERR_SIGNIN_CANCELLED);
        CHECK(sc_model(c)->signin_url[0] == '\0');
        sc_stop(c);
    }
}

static size_t big_channels(const oca_model *m) {
    size_t n = 0;
    for (size_t i = 0; i < m->n_channels; i++)
        if (m->channels[i].name && strncmp(m->channels[i].name, "big-", 4) == 0) n++;
    return n;
}

/* A channel list longer than one frame may carry: 300 channels, each with a
 * full-length topic, about 110 KB against a 65 KiB frame, so the daemon sends
 * it in pages. Every channel arrives through the frame layer, the stream is
 * never given up on, and the one past the first page has its topic whole. */
static void test_big_channel_list(void) {
    oca_queue q; oca_queue_init(&q);
    oca_net_frames *f = oca_net_frames_new(&q);
    CHECK(f != NULL);
    if (!f) return;
    static char names[300][16];
    char topic[OCW_MAX_TOPIC + 1];
    memset(topic, 'T', OCW_MAX_TOPIC); topic[OCW_MAX_TOPIC] = '\0';
    static ocw_channel_list_entry e[150];
    static uint8_t frame[OCW_MAX_FRAME_SIZE];
    int pushed = 0;
    for (int page = 0; page < 2; page++) {
        memset(e, 0, sizeof e);
        for (int i = 0; i < 150; i++) {
            int k = page * 150 + i;
            snprintf(names[k], sizeof names[k], "big-%03d", k);
            e[i].channel_id = 100 + (uint64_t)k; e[i].name = ocw_slice_str(names[k]); e[i].is_public = 1;
            e[i].joined = 1; e[i].kind = OCW_CHANNEL_KIND; e[i].topic = ocw_slice_str(topic);
            e[i].preview = ocw_slice_str("");
        }
        ocw_channel_list l = { 150, e };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_channel_list(&w, OCW_PROTOCOL_VERSION, &l) == OCW_OK);
        if (oca_net_frames_push(f, frame, w.len) == 0) pushed++;
    }
    CHECK(pushed == 2);                     /* not a stream given up halfway through the list */
    oca_model m; oca_model_init(&m);
    oca_ev *ev;
    while ((ev = oca_queue_try_pop(&q)) != NULL) { oca_model_apply(&m, ev); oca_ev_free(ev); }
    CHECK(big_channels(&m) == 300);         /* every one of them -- not 256 */
    const oca_channel *last = NULL;
    for (size_t i = 0; i < m.n_channels; i++)
        if (m.channels[i].name && strcmp(m.channels[i].name, "big-299") == 0) last = &m.channels[i];
    CHECK(last && last->topic && strlen(last->topic) == OCW_MAX_TOPIC);
    oca_model_free(&m);
    oca_net_frames_free(f);
    oca_queue_destroy(&q);
}

/* The published fingerprint is CHECKED (ARCH-10), and the certificate judged
 * in order: a trusted root's word; then a published fingerprint, which refuses
 * anything else even on this machine and even where the person trusted it;
 * then the person's trust; then loopback; then refused -- as changed when the
 * person trusted another. As a table, and then through a client: the right
 * fingerprint connects, one bit off does not and says why, and text that is
 * not a fingerprint is none, not a pin half-read. */
static void test_published_fingerprint(void) {
    uint8_t x[32], y[32];
    memset(x, 0x5a, sizeof x);
    memcpy(y, x, sizeof y);
    y[0] ^= 0x01;                       /* one bit is a different certificate */
    static const struct {
        int ca; int pub; int pin; const char *host; oca_cert_verdict want;
    } T[] = {   /* pub/pin: 0 none, 1 the one shown (x), 2 another (y) */
        { 1, 2, 2, "192.0.2.7", OCA_CERT_TAKEN },
        { 0, 1, 0, "127.0.0.1", OCA_CERT_TAKEN },
        { 0, 2, 0, "127.0.0.1", OCA_CERT_UNPUBLISHED },
        { 0, 2, 1, "192.0.2.7", OCA_CERT_UNPUBLISHED },
        { 0, 0, 1, "192.0.2.7", OCA_CERT_TAKEN },
        { 0, 0, 2, "192.0.2.7", OCA_CERT_CHANGED },
        { 0, 0, 2, "127.0.0.1", OCA_CERT_TAKEN },
        { 0, 0, 0, "192.0.2.7", OCA_CERT_UNTRUSTED },
        { 0, 0, 0, "::1",       OCA_CERT_TAKEN },
        { 0, 0, 0, "localhost", OCA_CERT_TAKEN },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        const unsigned char *pub = T[i].pub == 1 ? x : T[i].pub == 2 ? y : NULL;
        const unsigned char *pin = T[i].pin == 1 ? x : T[i].pin == 2 ? y : NULL;
        CHECK(oca_net_cert_verdict(T[i].ca, x, pub, pin, T[i].host) == T[i].want);
    }

    shown_cert real;
    cert_make(&real, 3);
    uint8_t other[32];
    memcpy(other, real.fp, sizeof other);
    other[0] ^= 0x01;
    char right[65], wrong[65];
    fp_hex(real.fp, sizeof real.fp, right, sizeof right);
    fp_hex(other, sizeof other, wrong, sizeof wrong);
    /* The certificate the workspace published: in. */
    {
        stc *c = sc_new("fp-right.openchime.test", "127.0.0.1", &SC_SIGNIN, 0, "ignored", NULL, 1, right);
        if (!c) return;
        oca_net_seam_step_peer(c->net, real.fp, 0, real.der, sizeof real.der);
        sc_feed_signin(c, DANA, OCW_ROLE_OWNER, SC_SESSION);
        sc_step(c);
        CHECK(sc_model(c)->authed);
        sc_stop(c);
    }
    /* One bit different: refused, never authenticated, and said why. */
    {
        stc *c = sc_new("fp-wrong.openchime.test", "127.0.0.1", &SC_SIGNIN, 0, "ignored", NULL, 1, wrong);
        if (!c) return;
        oca_net_seam_step_peer(c->net, real.fp, 0, real.der, sizeof real.der);
        sc_feed_signin(c, DANA, OCW_ROLE_OWNER, SC_SESSION);
        sc_step(c);
        CHECK(strstr(sc_model(c)->last_error, "certificate") != NULL);
        CHECK(!sc_model(c)->authed);
        CHECK(sc_count(c, OCW_MSG_HELLO) == 0);        /* nothing said to it */
        sc_stop(c);
    }
    /* Text that is not a fingerprint is no fingerprint. */
    {
        stc *c = sc_new("fp-junk.openchime.test", "127.0.0.1", &SC_SIGNIN, 0, "ignored", NULL, 1, "not-a-fingerprint");
        if (!c) return;
        oca_net_seam_step_peer(c->net, real.fp, 0, real.der, sizeof real.der);
        sc_feed_signin(c, DANA, OCW_ROLE_OWNER, SC_SESSION);
        sc_step(c);
        CHECK(sc_model(c)->authed);
        sc_stop(c);
    }
}

/* Trust instead of pinning (ARCH-10), off loopback -- the address given to the
 * client, no network: a certificate a trusted root vouches for under the
 * workspace's name is taken as it is; one nobody vouches for is shown to the
 * person -- its fingerprint and itself -- and taken only once they say so, and
 * then only that certificate; a CA-issued certificate replaces a trust the
 * person gave, which is forgotten; a re-key under a connected client is taken
 * when the root vouches for it, nobody asked. */
static void test_cert_trust(void) {
    {   /* A fingerprint as it is shown: upper case, colons, 16 bytes a line. */
        char out[128];
        CHECK(oca_fingerprint_format("00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff", 16,
                                    out, sizeof out) == 0);
        CHECK(!strcmp(out, "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF\n"
                           "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF"));
        CHECK(oca_fingerprint_format("not hex", 16, out, sizeof out) == -1);
    }
    const char *LAN = "192.0.2.7";
    mock_reset();
    ocp_secret sec = { mock_get, mock_put, mock_del, mock_each, NULL, NULL };
    shown_cert real, other, ca1, ca2;
    cert_make(&real, 1); cert_make(&other, 2); cert_make(&ca1, 3); cert_make(&ca2, 4);

    /* Self-signed, off loopback: shown, not talked to. */
    stc *c = sc_new(LAN, LAN, &SC_SIGNIN, 0, "ignored", &sec, 1, NULL);
    if (!c) return;
    const oca_model *m = sc_model(c);
    oca_net_seam_step_peer(c->net, real.fp, 0, real.der, sizeof real.der);
    sc_step(c);
    CHECK(m->cert_seq > 0);
    CHECK(!strcmp(m->cert_fp, real.hex) && !m->cert_changed);
    CHECK(der_is(m->cert_der, m->cert_der_len, real.hex));
    CHECK(!m->authed);
    CHECK(oca_net_step_sni(c->net)[0] == '\0');        /* an address: checked, never named */
    /* Not answered, and retried: asked again, and still not talked to. */
    {
        uint32_t asked = m->cert_seq;
        oca_client_reconnect(c->cl);
        sc_step(c);
        CHECK(m->cert_seq > asked);
        CHECK(!m->authed);
    }
    /* The person trusts it: in, and it is kept for next time. */
    CHECK(oca_client_trust_cert(c->cl, m->cert_fp) == 0);
    sc_feed_signin(c, DANA, OCW_ROLE_OWNER, SC_SESSION);
    sc_step(c);
    CHECK(m->authed);
    sc_stop(c);
    c = sc_new(LAN, LAN, &SC_SIGNIN, 0, "ignored", &sec, 1, NULL);
    if (!c) return;
    oca_net_seam_step_peer(c->net, real.fp, 0, real.der, sizeof real.der);
    sc_feed_signin(c, DANA, OCW_ROLE_OWNER, SC_SESSION);
    sc_step(c);
    CHECK(sc_model(c)->authed && sc_model(c)->cert_seq == 0);   /* no question asked */
    sc_stop(c);

    /* Another self-signed certificate: a change, shown as one, not taken on the
     * old trust. */
    c = sc_new(LAN, LAN, &SC_SIGNIN, 0, "ignored", &sec, 1, NULL);
    if (!c) return;
    oca_net_seam_step_peer(c->net, other.fp, 0, other.der, sizeof other.der);
    sc_step(c);
    CHECK(sc_model(c)->cert_seq > 0 && sc_model(c)->cert_changed && !sc_model(c)->authed);
    sc_stop(c);

    /* A certificate for the workspace's name, reached by its address: nothing
     * vouches for it there, so it is a question like any other. */
    c = sc_new(LAN, LAN, &SC_SIGNIN, 0, "ignored", &sec, 1, NULL);
    if (!c) return;
    oca_net_seam_step_peer(c->net, ca1.fp, 0, ca1.der, sizeof ca1.der);
    sc_step(c);
    CHECK(sc_model(c)->cert_seq > 0 && !sc_model(c)->authed);
    sc_stop(c);
    /* By its name, the root vouching: taken as it is, nobody asked. */
    c = sc_new("trust.openchime.test", LAN, &SC_SIGNIN, 0, "ignored", &sec, 1, NULL);
    if (!c) return;
    oca_net_seam_step_peer(c->net, ca1.fp, 1, ca1.der, sizeof ca1.der);
    sc_feed_signin(c, DANA, OCW_ROLE_OWNER, SC_SESSION);
    sc_step(c);
    CHECK(sc_model(c)->authed && sc_model(c)->cert_seq == 0);
    CHECK(strcmp(oca_net_step_sni(c->net), "trust.openchime.test") == 0);
    sc_stop(c);
    /* An old trust the person gave is forgotten once a root vouches. */
    {
        oca_store *chk = oca_store_open("ignored");
        uint8_t pin[OCN_TLS_FINGERPRINT_LEN];
        if (chk) { oca_store_set_secret(chk, &sec); oca_store_save_pin(chk, "trust.openchime.test", real.fp); oca_store_close(chk); }
        c = sc_new("trust.openchime.test", LAN, &SC_SIGNIN, 0, "ignored", &sec, 1, NULL);
        if (!c) return;
        oca_net_seam_step_peer(c->net, ca1.fp, 1, ca1.der, sizeof ca1.der);
        sc_feed_signin(c, DANA, OCW_ROLE_OWNER, SC_SESSION);
        sc_step(c);
        CHECK(sc_model(c)->authed);
        sc_stop(c);
        chk = oca_store_open("ignored");
        if (chk) {
            oca_store_set_secret(chk, &sec);
            CHECK(oca_store_load_pin(chk, "trust.openchime.test", pin) == 0);  /* ...forgotten */
            oca_store_close(chk);
        }
    }
    /* Re-keyed under a connected client that once trusted another: it comes
     * back on the new key, and nobody is asked anything. */
    {
        oca_store *chk = oca_store_open("ignored");
        if (chk) { oca_store_set_secret(chk, &sec); oca_store_save_pin(chk, "trust.openchime.test", real.fp); oca_store_close(chk); }
        c = sc_new("trust.openchime.test", LAN, &SC_SIGNIN, 0, "ignored", &sec, 1, NULL);
        if (!c) return;
        m = sc_model(c);
        oca_net_seam_step_peer(c->net, ca1.fp, 1, ca1.der, sizeof ca1.der);
        sc_feed_signin(c, DANA, OCW_ROLE_OWNER, SC_SESSION);
        sc_step(c);
        CHECK(m->authed && m->connected);
        oca_net_step_close(c->net);
        sc_step(c);
        CHECK(!m->connected);
        oca_net_seam_step_peer(c->net, ca2.fp, 1, ca2.der, sizeof ca2.der);
        sc_feed_signin(c, DANA, OCW_ROLE_OWNER, NULL);
        oca_client_reconnect(c->cl);
        sc_step(c);
        CHECK(m->connected && m->authed);
        CHECK(m->cert_seq == 0);
        CHECK(oca_net_step_connections(c->net) == 2);
        sc_stop(c);
    }
    mock_reset();
}

/* The daemon's answer to AUTH_DEVICE_BEGIN: a code good for `expires` s, polled
 * every `interval` s. */
static void sc_feed_device(stc *s, uint16_t interval, uint16_t expires) {
    ocw_auth_device d = { ocw_slice_str("device-secret"), ocw_slice_str("BCDF-GHJK"), ocw_slice_str("/device"),
                          interval, expires };
    FEED(s, ocw_encode_auth_device, &d);
}

/* The polls the client made, read; how many. */
static int sc_polls(stc *s) {
    int n = 0;
    ocw_rbuf p; ocw_auth_device_poll dp;
    while (sc_read(s, OCW_MSG_AUTH_DEVICE_POLL, &p))
        n += ocw_decode_auth_device_poll(&p, &dp) == OCW_OK && slice_is(dp.device_code, "device-secret");
    return n;
}

/* A local account signed in to with a device code (AUTH.md §8.11), on the held
 * clock: the client shows where to enter which code -- and, where no authority
 * vouches for the daemon, its fingerprint, for the browser's warning -- polls
 * once an interval and no more, and signs in on the token the approval brings;
 * a cancel and a code run out end it in words; an approval slower than the
 * daemon's limit for a connection not yet signed in keeps the connection,
 * which the polls hold, and nothing is said meanwhile. */
static void test_device_client(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    shown_cert self;
    cert_make(&self, 9);
    /* --- a daemon only a fingerprint vouches for (loopback, self-signed) --- */
    {
        stc *c = sc_new(NULL, "127.0.0.1", NULL, 1, NULL, NULL, 1, NULL);
        if (!c) { ocs_clock_release(); return; }
        const oca_model *m = sc_model(c);
        oca_net_seam_step_peer(c->net, self.fp, 0, self.der, sizeof self.der);
        sc_feed_hello(c);
        sc_feed_device(c, 1, 4);
        sc_step(c);
        ocw_rbuf p; ocw_auth_device_begin db;
        CHECK(sc_read(c, OCW_MSG_AUTH_DEVICE_BEGIN, &p) && ocw_decode_auth_device_begin(&p, &db) == OCW_OK &&
              slice_is(db.source, OCW_SOURCE_ID_LOCAL) && db.challenge.len == OCA_SIGNIN_CHALLENGE_LEN);
        CHECK(m->device_code[0] != '\0');
        CHECK(strcmp(m->device_url, "https://127.0.0.1:7000/device?code=BCDF-GHJK") == 0);
        CHECK(strcmp(m->device_code, "BCDF-GHJK") == 0);
        CHECK(strcmp(m->device_fp, self.hex) == 0);        /* for the browser's warning */
        CHECK(!m->authed);
        /* Not yet approved: polled once an interval. */
        sc_step(c);
        CHECK(sc_polls(c) == 0);                           /* not before its interval */
        sc_feed_error(c, OCW_ERR_AUTH_PENDING);
        ocs_clock_advance(1000);
        sc_step(c);
        CHECK(sc_polls(c) == 1 && !m->authed);
        /* Approved: the token, presented on this connection. */
        ocw_auth_device_token dt = { ocw_slice_str("device-token") };
        FEED(c, ocw_encode_auth_device_token, &dt);
        ocw_auth_ok ok = { DANA, OCW_ROLE_OWNER, 0, { SC_SESSION, OCW_SESSION_TOKEN_LEN } };
        FEED(c, ocw_encode_auth_ok, &ok);
        ocs_clock_advance(1000);
        sc_step(c);
        CHECK(sc_polls(c) == 1);
        ocw_auth a;
        CHECK(sc_read(c, OCW_MSG_AUTH, &p) && ocw_decode_auth(&p, &a) == OCW_OK && a.method == OCW_AUTH_OIDC &&
              slice_is(a.source, OCW_SOURCE_ID_LOCAL) && slice_is(a.credential, "device-token"));
        CHECK(m->authed && m->user_id != 0);
        CHECK(m->device_code[0] == '\0');
        CHECK(oca_net_step_connections(c->net) == 1);
        sc_stop(c);

        /* Cancel. */
        c = sc_new(NULL, "127.0.0.1", NULL, 1, NULL, NULL, 1, NULL);
        if (!c) { ocs_clock_release(); return; }
        oca_net_seam_step_peer(c->net, self.fp, 0, self.der, sizeof self.der);
        sc_feed_hello(c);
        sc_feed_device(c, 1, 4);
        sc_step(c);
        CHECK(sc_model(c)->device_code[0] != '\0');
        oca_client_cancel_signin(c->cl);
        CHECK(sc_step(c) == 0);
        CHECK(strstr(sc_model(c)->last_error, "cancelled") != NULL);
        sc_stop(c);
        /* A code nobody enters runs out: the clock past its life in one step,
         * one poll, and the daemon's word that it expired. */
        c = sc_new(NULL, "127.0.0.1", NULL, 1, NULL, NULL, 1, NULL);
        if (!c) { ocs_clock_release(); return; }
        oca_net_seam_step_peer(c->net, self.fp, 0, self.der, sizeof self.der);
        sc_feed_hello(c);
        sc_feed_device(c, 1, 4);
        sc_step(c);
        CHECK(sc_model(c)->device_code[0] != '\0');
        sc_feed_error(c, OCW_ERR_AUTH_EXPIRED);
        ocs_clock_advance(5000);
        CHECK(sc_step(c) == 0);
        CHECK(sc_polls(c) == 1);
        CHECK(strstr(sc_model(c)->last_error, "expired") != NULL && !sc_model(c)->authed);
        sc_stop(c);
    }

    /* --- a daemon a trusted root vouches for: no fingerprint, its own name --- */
    {
        stc *c = sc_new("web.openchime.test", "127.0.0.1", NULL, 1, NULL, NULL, 1, NULL);
        if (!c) { ocs_clock_release(); return; }
        const oca_model *m = sc_model(c);
        oca_net_seam_step_peer(c->net, self.fp, 1, self.der, sizeof self.der);
        sc_feed_hello(c);
        sc_feed_device(c, 1, 600);
        sc_step(c);
        CHECK(strcmp(m->device_url, "https://web.openchime.test:7000/device?code=BCDF-GHJK") == 0 &&
              m->device_fp[0] == '\0');
        /* An approval slower than a connection is given to sign in: the polls
         * keep it, three of them on the one connection, and nothing is said. */
        for (int k = 0; k < 3; k++) {
            sc_feed_error(c, OCW_ERR_AUTH_PENDING);
            ocs_clock_advance(1000);
            sc_step(c);
            CHECK(sc_polls(c) == 1);
        }
        CHECK(m->error_seq == 0 && m->device_code[0] != '\0');
        ocw_auth_device_token dt = { ocw_slice_str("device-token") };
        FEED(c, ocw_encode_auth_device_token, &dt);
        ocw_auth_ok ok = { DANA, OCW_ROLE_OWNER, 0, { SC_SESSION, OCW_SESSION_TOKEN_LEN } };
        FEED(c, ocw_encode_auth_ok, &ok);
        ocs_clock_advance(1000);
        sc_step(c);
        CHECK(m->authed && m->user_id != 0);
        CHECK(m->error_seq == 0);                          /* nothing was said */
        CHECK(oca_net_step_connections(c->net) == 1);
        sc_stop(c);
    }
    ocs_clock_release();
}

/* ---- encrypted DMs (PRIVATE-DM.md) --------------------------------------------- */

static const oca_pdm_view *pdm_of(const oca_model *m, uint64_t peer) {
    for (size_t i = 0; i < m->n_pdms; i++) if (m->pdms[i].peer == peer) return &m->pdms[i];
    return NULL;
}

static oca_channel *chan_of(const oca_model *m, uint64_t id) { return oca_model_channel((oca_model *)m, id); }

/* The daemon's relay of one handshake frame from one device to the other:
 * PDM_HS as PDM_HS_FOR, PDM_SEND as PDM_MSG. 1 if `from` had written one. */
static int pdm_relay(stc *from, uint16_t type, stc *to) {
    ocw_rbuf p;
    if (!sc_read(from, type, &p)) return 0;
    ocw_wbuf w; ocw_wbuf_init(&w, g_feed, sizeof g_feed);
    ocw_result r;
    if (type == OCW_MSG_PDM_HS) {
        ocw_pdm_hs h;
        if (ocw_decode_pdm_hs(&p, &h) != OCW_OK) return 0;
        r = ocw_encode_pdm_hs(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_HS_FOR, &h);
    } else {
        ocw_pdm_msg mm;
        if (ocw_decode_pdm_msg(&p, &mm) != OCW_OK) return 0;
        r = ocw_encode_pdm_msg(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_MSG, &mm);
    }
    sc_feed_frame(to, r == OCW_OK ? w.len : 0);
    sc_step(to);
    return 1;
}

/* The daemon's fan-out of a SEND in DM `id` to both its people, as message `mid`
 * by `author`: its body as it was sent, sealed. */
static int pdm_fan_send(stc *from, uint64_t author, uint64_t id, uint64_t mid, stc *a, stc *b) {
    ocw_rbuf p; ocw_send snd;
    if (!sc_read(from, OCW_MSG_SEND, &p) || ocw_decode_send(&p, &snd) != OCW_OK || snd.channel_id != id) return 0;
    char *body = malloc(snd.body.len + 1);
    if (!body) return 0;
    memcpy(body, snd.body.ptr, snd.body.len);
    body[snd.body.len] = '\0';
    int sealed = strstr(body, "private") == NULL && strstr(body, "answer") == NULL;   /* nothing of it in the clear */
    ocw_broadcast bc;
    memset(&bc, 0, sizeof bc);
    bc.message_id = mid; bc.channel_id = id; bc.author_id = author; bc.kind = OCW_MSG_KIND_MESSAGE;
    bc.body = ocw_slice_str(body);
    sc_feed_bc(a, &bc);
    sc_feed_bc(b, &bc);
    sc_step(a);
    sc_step(b);
    free(body);
    return sealed;
}

/* An encrypted DM between two clients, the test relaying for the daemon:
 * opening one with oneself is refused, and said; asked and accepted, the
 * handshake is carried and both have the same seven safety words; its channel is a DM with the other, marked e2e, on both; text
 * goes out sealed and is read on both -- the sender its own, kept, not
 * opened -- and an edit, a reaction and a delete work as in any DM; closed,
 * the other is told, nothing more is sent, and both forget it with its text;
 * and a declined invitation tells the asker why. */
static void test_pdm_frames(void) {
    stc *a = sc_start();
    stc *b = sc_start_as(ERIK, OCW_ROLE_MEMBER, NULL, NULL);
    if (!a || !b) { sc_stop(a); sc_stop(b); return; }
    const oca_model *ma = sc_model(a), *mb = sc_model(b);
    static const char *const caps[] = { OCW_CAP_PDM };
    sc_feed_caps(a, caps, 1); sc_step(a);
    sc_feed_caps(b, caps, 1); sc_step(b);
    sc_drop(a); sc_drop(b);
    ocw_rbuf p;

    /* To oneself: refused, and said so. */
    uint32_t refused = ma->pdm_refused_seq;
    oca_client_open_dm(a->cl, DANA, 1);
    sc_step(a);
    CHECK(ma->pdm_refused_seq != refused);
    CHECK(sc_count(a, OCW_MSG_PDM_OPEN) == 0);

    /* dana asks erik; erik is asked, and accepts on this device. */
    oca_client_open_dm(a->cl, ERIK, 1);
    sc_step(a);
    ocw_pdm_open po;
    CHECK(sc_read(a, OCW_MSG_PDM_OPEN, &p) && ocw_decode_pdm_open(&p, &po) == OCW_OK && po.peer == ERIK);
    uint8_t hs1[OCW_PDM_MAX_HS];
    size_t hs1n = po.hs.len < sizeof hs1 ? po.hs.len : sizeof hs1;
    memcpy(hs1, po.hs.ptr, hs1n);
    ocw_pdm_opened op = { 900, ERIK };
    FEED_STEP(a, ocw_encode_pdm_opened, &op);
    ocw_pdm_invite inv = { 900, DANA, { hs1, hs1n } };
    FEED_STEP(b, ocw_encode_pdm_invite, &inv);
    CHECK(pdm_of(ma, ERIK) && pdm_of(ma, ERIK)->state == OCA_PDM_EV_OPENING);
    CHECK(pdm_of(mb, DANA) && pdm_of(mb, DANA)->state == OCA_PDM_EV_INVITED);
    uint64_t id = pdm_of(mb, DANA) ? pdm_of(mb, DANA)->id : 0;
    CHECK(id == 900 && pdm_of(ma, ERIK) && id == pdm_of(ma, ERIK)->id);
    CHECK(chan_of(mb, id) == NULL);              /* nothing until it is accepted */
    oca_client_pdm_accept(b->cl, id);
    sc_step(b);
    CHECK(pdm_relay(b, OCW_MSG_PDM_HS, a));      /* the answer, to the opener */
    CHECK(pdm_relay(a, OCW_MSG_PDM_HS, b));      /* the last of the handshake */
    CHECK(pdm_relay(a, OCW_MSG_PDM_SEND, b));    /* the opener's first, empty, message */
    CHECK(pdm_of(ma, ERIK)->state == OCA_PDM_EV_OPEN && pdm_of(mb, DANA)->state == OCA_PDM_EV_OPEN);
    /* The same safety words, seven, on both. */
    {
        int spaces = 0;
        for (const char *p = pdm_of(ma, ERIK)->safety; *p; p++) spaces += *p == ' ';
        CHECK(pdm_of(ma, ERIK)->safety[0] && spaces == OCA_PDM_SAFETY_WORDS - 1);
    }
    CHECK(strcmp(pdm_of(ma, ERIK)->safety, pdm_of(mb, DANA)->safety) == 0);
    /* Its channel: a DM with the other, marked e2e, on both. */
    {
        static ocw_channel_info ci;
        memset(&ci, 0, sizeof ci);
        ci.channel_id = id; ci.kind = OCW_CHANNEL_KIND_DM; ci.name = ocw_slice_str(""); ci.joined = 1;
        ci.topic = ocw_slice_str(""); ci.e2e = 1;
        ci.peer_id = ERIK; FEED_STEP(a, ocw_encode_channel_info, &ci);
        ci.peer_id = DANA; FEED_STEP(b, ocw_encode_channel_info, &ci);
    }
    CHECK(chan_of(ma, id) && chan_of(mb, id));
    CHECK(chan_of(ma, id) && chan_of(mb, id) && chan_of(ma, id)->e2e && chan_of(mb, id)->e2e);
    CHECK(chan_of(ma, id) && chan_of(ma, id)->kind == OCW_CHANNEL_KIND_DM && chan_of(ma, id)->peer_id == ERIK);

    /* Both ways, as in any DM: sealed on the wire, read on both. */
    oca_client_send(a->cl, id, "the **private** words");
    sc_step(a);
    CHECK(pdm_fan_send(a, DANA, id, 950, a, b));
    CHECK(channel_has_body(mb, id, "the **private** words"));
    CHECK(channel_has_body(ma, id, "the **private** words"));
    oca_client_send(b->cl, id, "and a private answer");
    sc_step(b);
    CHECK(pdm_fan_send(b, ERIK, id, 951, a, b));
    CHECK(channel_has_body(ma, id, "and a private answer"));
    CHECK(channel_has_body(mb, id, "and a private answer"));
    /* One refused: what was sealed is not put back as text. */
    {
        uint32_t seq = ma->refused_seq;
        int held = oca_client_outbox_pending(a->cl);
        ocw_send sd;
        oca_client_send(a->cl, id, "refused words");
        sc_step(a);
        CHECK(sc_read(a, OCW_MSG_SEND, &p) && ocw_decode_send(&p, &sd) == OCW_OK && oca_client_outbox_pending(a->cl) == held + 1);
        uint8_t idem[OCW_IDEM_SIZE];
        memcpy(idem, sd.idem, sizeof idem);
        ocw_error er = { OCW_ERR_DLP_UNAVAILABLE, 0, { idem, OCW_IDEM_SIZE }, ocw_slice_str("") };
        FEED_STEP(a, ocw_encode_error, &er);
        CHECK(ma->refused_seq == seq + 1 && !ma->refused_text && ma->refused_channel == 0 && oca_client_outbox_pending(a->cl) == held);
    }

    /* An edit, a reaction, a delete. */
    uint64_t m1 = body_id(ma, id, "the **private** words");
    CHECK(m1 == 950);
    oca_client_edit(a->cl, id, m1, T_EDITED);
    sc_step(a);
    ocw_edit ed;
    CHECK(sc_read(a, OCW_MSG_EDIT, &p) && ocw_decode_edit(&p, &ed) == OCW_OK && ed.message_id == m1);
    {
        char *sealed = malloc(ed.body.len + 1);
        if (sealed) {
            memcpy(sealed, ed.body.ptr, ed.body.len); sealed[ed.body.len] = '\0';
            CHECK(strstr(sealed, "edited") == NULL);           /* sealed too */
            ocw_msg_edited me = { m1, id, DANA, 2000, ocw_slice_str(sealed) };
            ocw_action ea = { m1, id, DANA, ocw_slice_str(""), 0, 0 };   /* an edit is followed by its ACTION */
            FEED(a, ocw_encode_msg_edited, &me); FEED_STEP(a, ocw_encode_action, &ea);
            FEED(b, ocw_encode_msg_edited, &me); FEED_STEP(b, ocw_encode_action, &ea);
            free(sealed);
        }
    }
    CHECK(find_msg(mb, id, m1) && find_msg(mb, id, m1)->edited && strcmp(find_msg(mb, id, m1)->body, T_EDITED) == 0);
    CHECK(find_msg(ma, id, m1) && strcmp(find_msg(ma, id, m1)->body, T_EDITED) == 0);
    oca_client_react(b->cl, id, m1, "\xF0\x9F\x91\x8D", 1);
    sc_step(b);
    CHECK(sc_count(b, OCW_MSG_REACT) == 1);
    ocw_reaction_updated ru = { m1, id, ERIK, ocw_slice_str("\xF0\x9F\x91\x8D"), 1, 1 };
    FEED_STEP(a, ocw_encode_reaction_updated, &ru);
    CHECK(find_msg(ma, id, m1) && find_msg(ma, id, m1)->n_reactions == 1);
    uint64_t m2 = body_id(mb, id, "and a private answer");
    oca_client_delete(b->cl, id, m2);
    sc_step(b);
    ocw_delete dl;
    CHECK(sc_read(b, OCW_MSG_DELETE, &p) && ocw_decode_delete(&p, &dl) == OCW_OK && dl.message_id == m2);
    ocw_msg_deleted md = { m2, id, ERIK, ERIK, 3000 };
    FEED_STEP(a, ocw_encode_msg_deleted, &md);
    CHECK(find_msg(ma, id, m2) && find_msg(ma, id, m2)->deleted);

    /* dana closes it: erik is told; both forget it, and its text with it. */
    oca_client_pdm_close(a->cl, id);
    sc_step(a);
    ocw_pdm_end pe;
    CHECK(sc_read(a, OCW_MSG_PDM_END, &p) && ocw_decode_pdm_end(&p, &pe) == OCW_OK && pe.pdm_id == id &&
          pe.reason == OCW_PDM_END_CLOSED);
    FEED_STEP(b, ocw_encode_pdm_end, &pe);
    CHECK(pdm_of(mb, DANA) && pdm_of(mb, DANA)->state == OCA_PDM_EV_ENDED && pdm_of(mb, DANA)->reason == OCW_PDM_END_CLOSED);
    /* Nothing is sent: the session is gone, and erik's client says so. */
    sc_drop(b);
    uint32_t eseq = mb->error_seq;
    oca_client_send(b->cl, id, "too late");
    sc_step(b);
    CHECK(mb->error_seq != eseq && mb->last_error_kind == OCA_CERR_PDM_CLOSED);
    CHECK(sc_count(b, OCW_MSG_SEND) == 0);
    CHECK(!channel_has_body(ma, id, "too late") && !channel_has_body(mb, id, "too late"));
    oca_model_pdm_forget((oca_model *)mb, id);
    oca_model_pdm_forget((oca_model *)ma, id);
    CHECK(pdm_of(mb, DANA) == NULL && pdm_of(ma, ERIK) == NULL);
    CHECK(chan_of(mb, id) && chan_of(mb, id)->forgotten && chan_of(mb, id)->n_msgs == 0);

    /* A declined invitation: dana is told why. */
    oca_client_open_dm(a->cl, ERIK, 1);
    sc_step(a);
    CHECK(sc_read(a, OCW_MSG_PDM_OPEN, &p) && ocw_decode_pdm_open(&p, &po) == OCW_OK);
    hs1n = po.hs.len < sizeof hs1 ? po.hs.len : sizeof hs1;
    memcpy(hs1, po.hs.ptr, hs1n);
    op.pdm_id = 901;
    FEED_STEP(a, ocw_encode_pdm_opened, &op);
    inv.pdm_id = 901; inv.hs.ptr = hs1; inv.hs.len = hs1n;
    FEED_STEP(b, ocw_encode_pdm_invite, &inv);
    CHECK(pdm_of(mb, DANA) && pdm_of(mb, DANA)->state == OCA_PDM_EV_INVITED);
    oca_client_pdm_decline(b->cl, 901);
    sc_step(b);
    CHECK(sc_read(b, OCW_MSG_PDM_END, &p) && ocw_decode_pdm_end(&p, &pe) == OCW_OK && pe.pdm_id == 901 &&
          pe.reason == OCW_PDM_END_DECLINED);
    FEED_STEP(a, ocw_encode_pdm_end, &pe);
    CHECK(pdm_of(ma, ERIK) && pdm_of(ma, ERIK)->state == OCA_PDM_EV_ENDED && pdm_of(ma, ERIK)->reason == OCW_PDM_END_DECLINED);
    sc_stop(a);
    sc_stop(b);
}

/* What oca_pdm wrote through its write callback, for the tick test. */
static struct { uint8_t b[8192]; size_t n; } g_pdm_w[2];
static int pdm_write(void *wctx, const uint8_t *buf, size_t len) {
    int k = (int)(intptr_t)wctx;
    if (g_pdm_w[k].n + len > sizeof g_pdm_w[k].b) return -1;
    memcpy(g_pdm_w[k].b + g_pdm_w[k].n, buf, len);
    g_pdm_w[k].n += len;
    return 0;
}

/* The frames device `k` wrote, each handed as the daemon would hand it on to
 * `d` -- PDM_HS as PDM_HS_FOR, PDM_SEND as PDM_MSG -- and then forgotten. */
static void pdm_hand_on(int k, oca_pdm *d, oca_queue *q, int to) {
    size_t at = 0;
    uint8_t copy[8192];
    size_t n = g_pdm_w[k].n;
    memcpy(copy, g_pdm_w[k].b, n);
    g_pdm_w[k].n = 0;
    while (at + 4 <= n) {
        size_t fl = 4 + ((size_t)copy[at] << 24 | (size_t)copy[at + 1] << 16 | (size_t)copy[at + 2] << 8 | copy[at + 3]);
        ocw_header h; ocw_rbuf p;
        if (at + fl > n || ocw_parse_frame(copy + at, fl, &h, &p) != OCW_OK) break;
        uint8_t out[OCW_PDM_MAX_HS + 256]; ocw_wbuf w; ocw_wbuf_init(&w, out, sizeof out);
        int ok = 0;
        if (h.msg_type == OCW_MSG_PDM_HS) {
            ocw_pdm_hs hs;
            ok = ocw_decode_pdm_hs(&p, &hs) == OCW_OK && ocw_encode_pdm_hs(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_HS_FOR, &hs) == OCW_OK;
        } else if (h.msg_type == OCW_MSG_PDM_SEND) {
            ocw_pdm_msg mm;
            ok = ocw_decode_pdm_msg(&p, &mm) == OCW_OK && ocw_encode_pdm_msg(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_MSG, &mm) == OCW_OK;
        }
        if (ok) {
            ocw_header h2; ocw_rbuf p2;
            if (ocw_parse_frame(out, w.len, &h2, &p2) == OCW_OK) oca_pdm_frame(d, h2.msg_type, &p2, pdm_write, (void *)(intptr_t)to, q);
        }
        at += fl;
    }
}

/* The ENDED event in `q`, its reason; -1 when there is none. Others are dropped. */
static int pdm_ended(oca_queue *q) {
    int reason = -1;
    oca_ev *e;
    while ((e = oca_queue_try_pop(q)) != NULL) {
        if (e->type == OCA_EV_PDM && e->pdm_kind == OCA_PDM_EV_ENDED) reason = e->pdm_reason;
        oca_ev_free(e);
    }
    return reason;
}

/* The END a device wrote: its DM and reason; 0 when it wrote none. */
static uint64_t pdm_end_written(int k, uint8_t *reason) {
    ocw_header h; ocw_rbuf p; ocw_pdm_end pe;
    if (g_pdm_w[k].n < 4 || ocw_parse_frame(g_pdm_w[k].b, g_pdm_w[k].n, &h, &p) != OCW_OK ||
        h.msg_type != OCW_MSG_PDM_END || ocw_decode_pdm_end(&p, &pe) != OCW_OK) return 0;
    g_pdm_w[k].n = 0;
    *reason = pe.reason;
    return pe.pdm_id;
}

/* oca_pdm_tick, through its write callback, on the held clock: an open
 * session is ended when it has lasted OCA_PDM_LIMIT_MS -- not a moment before
 * -- or carried OCA_PDM_LIMIT_MSGS messages, the other side told (PDM_END,
 * closed) and the frontend told it ended; a session not yet open is left alone. */
static void test_pdm_tick(void) {
    ocs_clock_hold(OC_TEST_MONO_MS, OC_TEST_WALL_MS);
    static oca_pdm da, db;
    memset(&da, 0, sizeof da); memset(&db, 0, sizeof db);
    memset(g_pdm_w, 0, sizeof g_pdm_w);
    oca_queue qa, qb; oca_queue_init(&qa); oca_queue_init(&qb);
    oca_pdm_authed(&da, DANA, NULL, "acme"); da.enabled = 1;
    oca_pdm_authed(&db, ERIK, NULL, "acme"); db.enabled = 1;

    /* Two sessions opened between them, as the daemon carries them. */
    for (uint64_t id = 700; id <= 701; id++) {
        oca_cmd *c = oca_cmd_new(OCA_CMD_PDM_OPEN);
        c->channel_id = ERIK;
        oca_pdm_command(&da, c, pdm_write, (void *)(intptr_t)0, &qa);
        oca_cmd_free(c);
        ocw_header h; ocw_rbuf p; ocw_pdm_open po;
        CHECK(ocw_parse_frame(g_pdm_w[0].b, g_pdm_w[0].n, &h, &p) == OCW_OK && h.msg_type == OCW_MSG_PDM_OPEN &&
              ocw_decode_pdm_open(&p, &po) == OCW_OK);
        uint8_t hs1[OCW_PDM_MAX_HS]; size_t hn = po.hs.len < sizeof hs1 ? po.hs.len : sizeof hs1;
        memcpy(hs1, po.hs.ptr, hn);
        g_pdm_w[0].n = 0;
        uint8_t f[OCW_PDM_MAX_HS + 64]; ocw_wbuf w;
        ocw_pdm_opened op = { id, ERIK };
        ocw_wbuf_init(&w, f, sizeof f);
        CHECK(ocw_encode_pdm_opened(&w, OCW_PROTOCOL_VERSION, &op) == OCW_OK && ocw_parse_frame(f, w.len, &h, &p) == OCW_OK);
        oca_pdm_frame(&da, h.msg_type, &p, pdm_write, (void *)(intptr_t)0, &qa);
        ocw_pdm_invite inv = { id, DANA, { hs1, hn } };
        ocw_wbuf_init(&w, f, sizeof f);
        CHECK(ocw_encode_pdm_invite(&w, OCW_PROTOCOL_VERSION, &inv) == OCW_OK && ocw_parse_frame(f, w.len, &h, &p) == OCW_OK);
        oca_pdm_frame(&db, h.msg_type, &p, pdm_write, (void *)(intptr_t)1, &qb);
        c = oca_cmd_new(OCA_CMD_PDM_ACCEPT);
        c->channel_id = id;
        oca_pdm_command(&db, c, pdm_write, (void *)(intptr_t)1, &qb);
        oca_cmd_free(c);
        pdm_hand_on(1, &da, &qa, 0);      /* the answer, to the opener */
        pdm_hand_on(0, &db, &qb, 1);      /* the last of the handshake and the first message */
    }
    CHECK(pdm_ended(&qa) == -1 && pdm_ended(&qb) == -1);
    char *sealed = oca_pdm_seal(&da, 700, "open");
    CHECK(sealed != NULL);                  /* both open: it seals */
    free(sealed);
    /* A message's text is at most OCA_PDM_MAX_TEXT bytes: one more is not sealed. */
    {
        static char big[OCA_PDM_MAX_TEXT + 2];
        memset(big, 'x', OCA_PDM_MAX_TEXT); big[OCA_PDM_MAX_TEXT] = 0;
        sealed = oca_pdm_seal(&da, 700, big);
        CHECK(sealed != NULL);
        free(sealed);
        big[OCA_PDM_MAX_TEXT] = 'x'; big[OCA_PDM_MAX_TEXT + 1] = 0;
        CHECK(oca_pdm_seal(&da, 700, big) == NULL);
    }
    /* A third, asked for and never answered: not open, so not the tick's. */
    {
        oca_cmd *c = oca_cmd_new(OCA_CMD_PDM_OPEN);
        c->channel_id = FAYE;
        oca_pdm_command(&da, c, pdm_write, (void *)(intptr_t)0, &qa);
        oca_cmd_free(c);
        g_pdm_w[0].n = 0;
    }
    uint8_t reason = 0;

    /* A moment short of the limit: nothing. */
    ocs_clock_advance(OCA_PDM_LIMIT_MS - 1);
    oca_pdm_tick(&da, oca_model_now_ms(), pdm_write, (void *)(intptr_t)0, &qa);
    CHECK(g_pdm_w[0].n == 0 && pdm_ended(&qa) == -1);
    /* erik's 701 has carried as many messages as a session may. */
    for (int i = 0; i < OCA_PDM_CLIENT_MAX; i++)
        if (db.s[i].used && db.s[i].id == 701) db.s[i].msgs = OCA_PDM_LIMIT_MSGS;
    oca_pdm_tick(&db, oca_model_now_ms(), pdm_write, (void *)(intptr_t)1, &qb);
    CHECK(pdm_end_written(1, &reason) == 701 && reason == OCW_PDM_END_CLOSED);
    CHECK(pdm_ended(&qb) == OCW_PDM_END_CLOSED);
    CHECK(!oca_pdm_holds(&db, 701) && oca_pdm_holds(&db, 700));
    /* At the limit: dana's two open ones end, each told; the unanswered stays. */
    ocs_clock_advance(1);
    oca_pdm_tick(&da, oca_model_now_ms(), pdm_write, (void *)(intptr_t)0, &qa);
    int ends = 0;
    {
        size_t at = 0;
        while (at + 4 <= g_pdm_w[0].n) {
            size_t fl = 4 + ((size_t)g_pdm_w[0].b[at] << 24 | (size_t)g_pdm_w[0].b[at + 1] << 16 |
                             (size_t)g_pdm_w[0].b[at + 2] << 8 | g_pdm_w[0].b[at + 3]);
            ocw_header h; ocw_rbuf p; ocw_pdm_end pe;
            if (ocw_parse_frame(g_pdm_w[0].b + at, fl, &h, &p) == OCW_OK && h.msg_type == OCW_MSG_PDM_END &&
                ocw_decode_pdm_end(&p, &pe) == OCW_OK && (pe.pdm_id == 700 || pe.pdm_id == 701) &&
                pe.reason == OCW_PDM_END_CLOSED) ends++;
            at += fl;
        }
        g_pdm_w[0].n = 0;
    }
    CHECK(ends == 2);
    CHECK(pdm_ended(&qa) == OCW_PDM_END_CLOSED);
    CHECK(!oca_pdm_holds(&da, 700) && !oca_pdm_holds(&da, 701));
    {
        int waiting = 0;
        for (int i = 0; i < OCA_PDM_CLIENT_MAX; i++) waiting += da.s[i].used && da.s[i].peer == FAYE;
        CHECK(waiting == 1);
    }
    oca_pdm_free(&da);
    oca_pdm_free(&db);
    oca_queue_destroy(&qa);
    oca_queue_destroy(&qb);
    ocs_clock_release();
}

/* ---- the call relay's address (AUDIO.md §4) ------------------------------------ */

/* The names this test's resolver knows, by family; what it was asked. */
static int g_lookups;
static int relay_resolver(void *ctx, const char *host, int family, struct sockaddr_storage *ss, int *len) {
    (void)ctx;
    g_lookups++;
    int v4 = !strcmp(host, "localhost") || !strcmp(host, "both.example");
    int v6 = !strcmp(host, "localhost") || !strcmp(host, "both.example") || !strcmp(host, "v6only.example");
    memset(ss, 0, sizeof *ss);
    if (family == AF_INET && v4) {
        struct sockaddr_in *a = (struct sockaddr_in *)ss;
        a->sin_family = AF_INET; a->sin_addr.s_addr = htonl(0x7f000001u);
        *len = (int)sizeof *a;
        return 0;
    }
    if (family == AF_INET6 && v6) {
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)ss;
        a->sin6_family = AF_INET6; a->sin6_addr = in6addr_loopback;
        *len = (int)sizeof *a;
        return 0;
    }
    return -1;
}

/* The call engine's relay address, the names looked up by the test's own
 * resolver: an address is used as it is, nothing looked up; a name is IPv4
 * first -- some networks carry UDP on IPv4 only -- and IPv6 when that is all
 * there is; nothing, and there is no address. */
static void test_call_relay_family(void) {
    occ_call_set_resolver(relay_resolver, NULL);
    struct sockaddr_storage ss; int len = 0;
    g_lookups = 0;
    CHECK(occ_call_relay_addr("127.0.0.1", 9000, &ss, &len) == 0 && ss.ss_family == AF_INET &&
          ntohs(((struct sockaddr_in *)&ss)->sin_port) == 9000);
    CHECK(occ_call_relay_addr("::1", 9001, &ss, &len) == 0 && ss.ss_family == AF_INET6 &&
          ntohs(((struct sockaddr_in6 *)&ss)->sin6_port) == 9001 && len == (int)sizeof(struct sockaddr_in6));
    CHECK(occ_call_relay_addr("2001:db8::10", 9002, &ss, &len) == 0 && ss.ss_family == AF_INET6);
    CHECK(g_lookups == 0);                  /* an address is not looked up */
    CHECK(occ_call_relay_addr("localhost", 9000, &ss, &len) == 0 && ss.ss_family == AF_INET &&
          ntohs(((struct sockaddr_in *)&ss)->sin_port) == 9000);
    CHECK(occ_call_relay_addr("both.example", 9000, &ss, &len) == 0 && ss.ss_family == AF_INET);
    CHECK(occ_call_relay_addr("v6only.example", 9003, &ss, &len) == 0 && ss.ss_family == AF_INET6 &&
          ntohs(((struct sockaddr_in6 *)&ss)->sin6_port) == 9003);
    CHECK(occ_call_relay_addr("nowhere.example", 9000, &ss, &len) != 0);
    CHECK(occ_call_relay_addr("", 9000, &ss, &len) != 0);
    occ_call_set_resolver(NULL, NULL);
}

/* The call engine's tap for a call's transcript (CALLS.md §8.5): every frame
 * the call sends reaches it, as the call sends it; while muted, only word
 * that a frame was not sent; and none once it is taken away. */
static pthread_mutex_t g_hd_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_hd_cv = PTHREAD_COND_INITIALIZER;
static int g_hd_frames, g_hd_quiet, g_hd_odd;
static void hd_source(void *ctx, int16_t *pcm, int n) {
    (void)ctx;
    for (int i = 0; i < n; i++) pcm[i] = (int16_t)(i & 1 ? 3000 : -3000);
}
static void hd_sink(void *ctx, const int16_t *pcm, int n) { (void)ctx; (void)pcm; (void)n; }
static void hd_heard(void *ctx, const int16_t *frame) {
    (void)ctx;
    pthread_mutex_lock(&g_hd_mu);
    if (frame) g_hd_frames++; else g_hd_quiet++;
    if (frame && frame[0] == 0 && frame[1] == 0) g_hd_odd++;     /* nothing came through */
    pthread_cond_broadcast(&g_hd_cv);
    pthread_mutex_unlock(&g_hd_mu);
}
/* Until the engine has told `quiet` frames not sent, or `frames` sent ones:
 * an outcome either way, so no wait is timed. */
static void hd_wait(int frames, int quiet) {
    pthread_mutex_lock(&g_hd_mu);
    while (g_hd_frames < frames && g_hd_quiet < quiet) pthread_cond_wait(&g_hd_cv, &g_hd_mu);
    pthread_mutex_unlock(&g_hd_mu);
}

static void test_call_engine_heard(void) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    CHECK(s >= 0 && bind(s, (struct sockaddr *)&a, sizeof a) == 0 && getsockname(s, (struct sockaddr *)&a, &al) == 0);
    occ_call_engine_opts o;
    memset(&o, 0, sizeof o);
    o.source = hd_source;
    o.sink = hd_sink;
    occ_call_engine *e = occ_call_engine_new(&o);
    CHECK(e != NULL);
    if (!e || s < 0) { if (s >= 0) close(s); return; }
    const occ_call_media *md = occ_call_engine_media();
    static const uint8_t tok[16] = { 1, 2, 3 };
    g_hd_frames = g_hd_quiet = g_hd_odd = 0;
    occ_call_engine_set_heard(e, hd_heard, NULL);
    CHECK(md->start(e, "127.0.0.1", ntohs(a.sin_port), tok, sizeof tok, 42, 0) == 0);
    hd_wait(3, 1 << 30);
    pthread_mutex_lock(&g_hd_mu);
    CHECK(g_hd_frames >= 3 && g_hd_quiet == 0);
    int base = g_hd_frames;
    pthread_mutex_unlock(&g_hd_mu);
    /* Muted: told within a few frames, and from the first frame not sent on,
     * no sent one follows. */
    occ_call_engine_set_mute(e, 1);
    hd_wait(base + 50, 1);
    pthread_mutex_lock(&g_hd_mu);
    CHECK(g_hd_quiet >= 1);
    int sent = g_hd_frames;
    pthread_mutex_unlock(&g_hd_mu);
    hd_wait(sent + 1, 4);
    pthread_mutex_lock(&g_hd_mu);
    CHECK(g_hd_quiet >= 4 && g_hd_frames == sent && g_hd_odd == 0);
    pthread_mutex_unlock(&g_hd_mu);
    /* Taken away: nothing more, though the call goes on. */
    occ_call_engine_set_heard(e, NULL, NULL);
    pthread_mutex_lock(&g_hd_mu);
    int was = g_hd_frames + g_hd_quiet;
    pthread_mutex_unlock(&g_hd_mu);
    occ_call_engine_set_mute(e, 0);
    md->stop(e);
    CHECK(g_hd_frames + g_hd_quiet == was);
    occ_call_engine_free(e);
    close(s);
}

/* The email settings as the terminal's one line: written, read back, a part
 * left out kept, and what is not understood changing nothing. */
/* Apps in the model (docs/details/APPS.md §9): the list replaces the last one
 * only when it is whole; an install's secrets are taken once; a refusal is
 * kept until it is shown; a manifest reads in words, each scope by what it
 * allows, and a broken one says what is wrong. */
static void test_apps_model(void) {
    oca_model m; oca_model_init(&m);
    static const char MF[] = "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\","
        "\"version\":\"1.0.0\",\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"in-workspace\","
        "\"entry\":\"main.js\",\"scopes\":[\"chat:write\",\"commands\",\"app_mentions:read\"],\"outbound_hosts\":[\"api.example.com\"],"
        "\"secrets\":[{\"name\":\"PAGER_KEY\",\"description\":\"The pager's key\"}],"
        "\"commands\":[{\"name\":\"standup\",\"description\":\"Post today's update\",\"scope\":\"workspace\"}],\"events\":[\"app_mention\"]}";
    char words[2048];
    CHECK(oca_app_describe(MF, sizeof MF - 1, words, sizeof words) == 1);
    const ocw_scope *cw = ocw_scope_find("chat:write", 10);
    CHECK(cw && strstr(words, "Standup 1.0.0, an app that runs inside this workspace, by Me.") && strstr(words, cw->desc) &&
          strstr(words, "  - api.example.com") && strstr(words, "PAGER_KEY: The pager's key") &&
          strstr(words, "/standup: Post today's update") && strstr(words, "It is told of: app_mention"));
    CHECK(oca_app_describe("{\"schema\":1}", 12, words, sizeof words) == -1 && strstr(words, "Not an app's manifest: ") && strstr(words, "`id`"));

    oca_ev e; memset(&e, 0, sizeof e);
    for (int k = 0; k < 2; k++) {
        e.type = OCA_EV_APP_ROW;
        e.app = calloc(1, sizeof *e.app);
        e.app->id = (uint64_t)(k + 1);
        e.app->pending = (uint8_t)(k == 0);
        snprintf(e.app->app_key, sizeof e.app->app_key, "%s", k ? "oncall" : "standup");
        oca_model_apply(&m, &e);
        free(e.app); e.app = NULL;
        CHECK(!m.apps_have && m.n_apps == 0);   /* not yet whole */
    }
    e.type = OCA_EV_APPS_END; oca_model_apply(&m, &e);
    CHECK(m.apps_have && m.n_apps == 2 && m.apps[0].pending && strcmp(m.apps[1].app_key, "oncall") == 0);
    oca_model_apply(&m, &e);   /* an empty list, whole */
    CHECK(m.n_apps == 0 && m.apps_have);

    char bot[96], lvl[96], sig[96], cli[96];
    uint64_t inst = 0;
    CHECK(oca_model_take_app_secrets(&m, bot, lvl, sig, cli, sizeof bot, &inst) == 0);
    e.type = OCA_EV_APP_SECRETS; e.message_id = 9;
    e.body = strdup("ocpt_bot"); e.topic = strdup(""); e.preview = strdup("00ff"); e.blocks = strdup("c1c1");
    oca_model_apply(&m, &e);
    free(e.body); free(e.topic); free(e.preview); free(e.blocks); e.body = e.topic = e.preview = e.blocks = NULL;
    CHECK(oca_model_take_app_secrets(&m, bot, lvl, sig, cli, sizeof bot, &inst) == 1 && inst == 9 && strcmp(bot, "ocpt_bot") == 0 &&
          lvl[0] == '\0' && strcmp(sig, "00ff") == 0 && strcmp(cli, "c1c1") == 0);
    CHECK(oca_model_take_app_secrets(&m, bot, lvl, sig, cli, sizeof bot, &inst) == 0 && m.app_bot_token[0] == '\0' &&
          m.app_client_secret[0] == '\0');
    /* Only a client secret, as an upload or a regeneration sends it. */
    e.type = OCA_EV_APP_SECRETS; e.message_id = 12; e.blocks = strdup("c2c2");
    oca_model_apply(&m, &e);
    free(e.blocks); e.blocks = NULL;
    CHECK(oca_model_take_app_secrets(&m, bot, lvl, sig, cli, sizeof bot, &inst) == 1 && inst == 12 && bot[0] == '\0' &&
          strcmp(cli, "c2c2") == 0);

    e.type = OCA_EV_APP_REFUSED; e.body = strdup("it is not signed");
    oca_model_apply(&m, &e);
    free(e.body); e.body = NULL;
    char why[300];
    CHECK(oca_model_take_app_refusal(&m, why, sizeof why) == 1 && strcmp(why, "it is not signed") == 0);
    CHECK(oca_model_take_app_refusal(&m, why, sizeof why) == 0);

    e.type = OCA_EV_APP_DELEGATES; e.dels = calloc(1, sizeof *e.dels); e.n_dels = 1;
    snprintf(e.dels[0].fingerprint, sizeof e.dels[0].fingerprint, "aa:bb");
    oca_model_apply(&m, &e);
    CHECK(e.dels == NULL && m.app_dels_have && m.n_app_dels == 1 && strcmp(m.app_dels[0].fingerprint, "aa:bb") == 0);

    /* An inbound webhook's address, shown once and gone when taken. */
    char url[300];
    CHECK(oca_model_take_app_hook(&m, url, sizeof url, &inst) == 0);
    e.type = OCA_EV_APP_HOOK; e.message_id = 4; e.body = strdup("https://chat.example/hooks/abcd");
    oca_model_apply(&m, &e);
    free(e.body); e.body = NULL;
    CHECK(oca_model_take_app_hook(&m, url, sizeof url, &inst) == 1 && inst == 4 && strcmp(url, "https://chat.example/hooks/abcd") == 0);
    CHECK(oca_model_take_app_hook(&m, url, sizeof url, &inst) == 0 && m.app_hook_url[0] == '\0');
    /* The accounts connected to apps: the list taken from the event, whole. */
    e.type = OCA_EV_APP_LINKS; e.status = 1; e.links = calloc(2, sizeof *e.links); e.n_links = 2;
    e.links[1].install_id = 4;
    oca_model_apply(&m, &e);
    CHECK(e.links == NULL && m.app_links_have && m.app_links_all && m.n_app_links == 2 && m.app_links[1].install_id == 4);
    /* The apps acting as me: the list taken from the event, whole, and replaced by the next. */
    CHECK(!m.app_grants_have);
    e.type = OCA_EV_APP_GRANTS; e.grants = calloc(2, sizeof *e.grants); e.n_grants = 2;
    e.grants[1].install_id = 6;
    snprintf(e.grants[1].scopes, sizeof e.grants[1].scopes, "todos:read");
    oca_model_apply(&m, &e);
    CHECK(e.grants == NULL && m.app_grants_have && m.n_app_grants == 2 && m.app_grants[1].install_id == 6 &&
          strcmp(m.app_grants[1].scopes, "todos:read") == 0);
    e.type = OCA_EV_APP_GRANTS; e.grants = NULL; e.n_grants = 0;   /* the last one revoked */
    oca_model_apply(&m, &e);
    CHECK(m.app_grants_have && m.n_app_grants == 0 && m.app_grants == NULL);
    /* A code naming an app that asks only to act as me: mine to approve. */
    e.type = OCA_EV_APP_CODE; e.status = 1; e.app = calloc(1, sizeof *e.app);
    snprintf(e.app->name, sizeof e.app->name, "Standup");
    e.body = strdup("BCDFGHJK"); e.topic = strdup("https://svc.example/cb");
    oca_model_apply(&m, &e);
    free(e.app); e.app = NULL; free(e.body); e.body = NULL; free(e.topic); e.topic = NULL; e.status = 0;
    CHECK(m.app_code_have && m.app_code_as_me && strcmp(m.app_code, "BCDFGHJK") == 0);
    oca_model_clear_app_code(&m);
    CHECK(!m.app_code_have && !m.app_code_as_me);
    oca_model_free(&m);
}

static void test_email_prefs_line(void) {
    ocw_email_prefs p = { 7, 1, 30, 0, 0x3E, 480, 1 }, q = p;
    char s[96];
    oca_email_prefs_words(&p, s, sizeof s);
    CHECK(strcmp(s, "mentions 30; digest off; devices on") == 0);
    CHECK(oca_email_prefs_read("digest mon,wed 17:05; devices off", &p) == 0 && p.mentions && p.delay_min == 30 && p.digest && p.digest_days == 0x0A &&
          p.digest_min == 17 * 60 + 5 && !p.new_signin);
    oca_email_prefs_words(&p, s, sizeof s);
    CHECK(strcmp(s, "mentions 30; digest mon,wed 17:05; devices off") == 0 && oca_email_prefs_read(s, &q) == 0 && memcmp(&p, &q, sizeof p) == 0);
    CHECK(oca_email_prefs_read("mentions off; digest daily", &p) == 0 && !p.mentions && p.digest_days == 0x7F && p.digest_min == 17 * 60 + 5);
    static const char *const BAD[] = { "mentions 45", "mentions", "digest someday 08:00", "digest daily 24:00", "digest daily 8", "devices maybe", "hello", "digest daily 08:00 please" };
    q = p;
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) CHECK(oca_email_prefs_read(BAD[i], &p) == -1 && memcmp(&p, &q, sizeof p) == 0);
}

int run_client_core_tests(void) {
    printf("test_client_core: sidebar, resolve, .well-known metadata, a published fingerprint, last-error, secret-routing, connect+auth, channel-list, send round-trip, unread (what a badge counts), thread-reply notices, backfill, attachments, webhooks, client-settings, profile, seen-by, catch-up, channel description, persisted store, v3 workspace upgrade, workspace book, cached history, session reconnect, offline outbox, a channel list past one frame\n");
    if (oc_test_mkdtemp("client_core", g_dir, sizeof g_dir) != 0) {
        printf("  FAIL test_client_core: no directory of its own under $TMPDIR\n");
        return failures + 1;
    }

    test_group_dm_title();
    test_call_engine_heard();
    test_missed_calls_model();
    test_invite_batch();
    test_idle_presence();
    test_focus();
    test_auto_status_call();
    test_read_upto();
    test_sidebar_options();
    test_smart_punct();
    test_channel_prefixes();
    test_channel_templates();
    test_message_blocks();
    test_app_views();
    test_app_options();
    test_app_commands();
    test_app_bot_and_ephemeral();
    test_activity_from();
    test_audio_pref_check();
    test_last_reactable();
    test_snippet_offer();
    test_action_pairing();
    test_groups_model();
    test_chanmem_overlap();
    test_sidebar();
    test_sidebar_folders();
    test_closed_sidebar();
    test_sidebar_limits();
    test_sidebar_pinned();
    test_search_target();
    test_timed_mute_model();
    test_rail_opts();
    test_chan_colors();
    test_new_channel_takes_the_default_level();
    test_channel_info_seq();
    test_srvalerts_model();
    test_presence_offline();
    test_restore_model();
    test_poll_model();
    test_table_preview();
    test_list_time_live();
    test_moved_told();
    test_threads_order();
    test_private_left();
    test_offline_draft();
    test_named_drafts();
    test_call_camera_resume();
    test_pdm_safety_words();
    test_workspace_settings_model();
    test_change_windows_model();
    test_broadcast_model();
    test_broadcast_at_cap();
    test_broadcast_check();
    test_broadcast_check_dm();
    test_broadcast_mentions_me();
    test_id_mentions();
    test_spoiler_mentions_me();
    test_thread_meta_live();
    test_author_face();
    test_broadcast_stored_model();
    test_muted_people_model();
    test_workspace_sender_model();
    test_time_preview();
    test_spoiler_preview();
    test_edit_preview();
    test_badge_tiers();
    test_osnotify_null();
    test_feedback();
    test_notify_scan();
    test_thread_notices();
    test_also_channel_replies();
    test_unread_counts_what_notifies();
    test_capabilities();
    test_emoji_aliases();
    test_settings_snapshot_whole();
    test_presence_after_reconnect();
    test_server_build();
    test_deployment_name();
    test_invitation_text();
    test_reset_text();
    test_search_truncated();
    test_activity_superseded();
    test_emoticons();
    test_addressable_targets();
    test_pins();
    test_summary_model();
    test_resolve();
    test_resolve_literals();
    test_wellknown_parse();
    test_releasenotes();
    test_last_error();
    test_xfer_table();
    test_workspace_key();
    test_sni_name();
    test_store_adopt();
    test_workspace_move();
    test_secret_routing();
    test_store_no_persistence_without_keyring();
    test_workspace_book();
    test_workspace_audience();
    test_session_owner();
    test_store_legacy_entry();
    test_store_v4_entry();
    test_device_key();

    /* Pin the process timezone before any client connects, so the offset the
     * core sends on connect (ARCH-103) is a value that cannot be confused with
     * an unwritten one: +05:30 is non-zero AND not a whole hour, so neither a
     * default nor a truncating bug can produce it by accident. */
    const char *tz_saved = getenv("TZ");
    char tz_saved_buf[64] = "";
    if (tz_saved) snprintf(tz_saved_buf, sizeof tz_saved_buf, "%s", tz_saved);
    setenv("TZ", "Asia/Kolkata", 1);
    tzset();

    /* The client on a stepped connection, the test playing the daemon. */
    test_signin_frames();
    test_send_frames();
    test_typing_frames();
    test_reaction_frames();
    test_seen_by_frames();
    test_mark_all_read_frames();
    test_second_device_frames();
    test_description_frames();
    test_summary_frames();
    test_who_reacted_frames();
    test_poll_frames();
    test_notify_prefs_frames();
    test_settings_frames();
    test_settings_unsaved();
    test_password_change_frames();
    test_thread_reply_frames();
    test_search_frames();
    test_channel_frames();
    test_logout_frames();
    test_upload_frames();
    test_file_paging_frames();
    test_file_folder_frames();
    test_preview_frames();
    test_fetches_answered();
    test_channel_made();
    test_send_pinned();
    test_video_frames();
    test_vm_transcript_frames();
    test_may_call();
    test_audio_clip_frames();
    test_snippet_edit_frames();
    test_multi_file_frames();
    test_post_over_a_lost_write();
    test_post_unacknowledged();
    test_post_refused();
    test_upload_refused();
    test_recap_core();
    test_tasks_model();
    test_heavy_queued_model();
    test_dm_conversion_model();
    test_may_post();
    test_admin_bulk();
    test_search_kinds();
    test_alt_text_frames();
    test_create_channel_frame();
    test_bookmarks_model();
    test_invitee_joined_model();
    test_send_refused_model();
    test_add_to_dm();
    test_directory_filters();
    test_file_access_model();
    test_suggestions_model();
    test_channel_feeds_model();
    test_agent_frames();
    test_mcp_frames();
    test_webhook_frames();
    test_roles_frames();
    test_fatal_error_no_notice();
    test_read_aloud_frames();
    test_voice_input_frames();
    test_session_persistence_frames();
    test_reconnect_frames();
    test_cursor_resume_frames();
    test_outbox_count_frames();
    test_offline_outbox_frames();
    test_outbox_kinds();
    test_outbox_refused();
    test_pdm_frames();
    test_pdm_tick();
    test_call_relay_family();

    /* Put the process timezone back: it is global state, and a later suite
     * reading a local time should not inherit this one's fixture. */
    if (tz_saved_buf[0]) setenv("TZ", tz_saved_buf, 1);
    else                 unsetenv("TZ");
    tzset();

    test_lookup();
    test_browser_signin();
    test_big_channel_list();
    test_published_fingerprint();
    test_cert_trust();
    test_out_of_office();
    test_device_client();
    test_word_diff();
    test_tidy_candidates();
    test_notify_mark_listed();
    test_tidy_visit_kept();
    test_mark_read_server_count();
    test_email_prefs_line();
    test_apps_model();
    oc_test_rmtree(g_dir);
    test_summary_file_frames();
    test_summary_thread_frames();
    return failures;
}
