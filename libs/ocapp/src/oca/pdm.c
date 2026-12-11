/* Encrypted DMs on the client: see pdm.h and PRIVATE-DM.md. */

#include "oca/pdm.h"

#include "ocx/hpke.h"
#include "oca/model.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>

enum {
    S_OPENING = 1,   /* this device opened it: handshake 1 sent, waiting for 2 */
    S_INVITED,       /* the other person opened it: waiting for this person to decide */
    S_ANSWERED,      /* accepted here: handshake 2 sent, waiting for 3 */
    S_HELD,          /* done, but the other device's key changed: nothing is sent */
    S_OPEN,
    S_STARTING,      /* accepted here, handshake done: waiting for the opener's first message,
                        before which this side's ratchet has nothing to send with */
};

/* A sealed body: this, then the ratchet's header and the ciphertext in base64,
 * so it is text wherever a body is taken for text. */
static const char SEAL_PREFIX[] = "oc-e2e:1:";
#define SEAL_PREFIX_LEN (sizeof SEAL_PREFIX - 1)

static const char PROLOGUE[] = "OpenChime private DM v1";

/* Both sides give the same prologue: the name, then the opener and the peer. */
static size_t prologue(uint64_t opener, uint64_t peer, uint8_t out[64]) {
    size_t n = sizeof PROLOGUE - 1;
    memcpy(out, PROLOGUE, n);
    for (int i = 0; i < 8; i++) out[n + i] = (uint8_t)(opener >> (56 - 8 * i));
    for (int i = 0; i < 8; i++) out[n + 8 + i] = (uint8_t)(peer >> (56 - 8 * i));
    return n + 16;
}

static void sess_free(oca_pdm_sess *s) {
    if (s->r) { ocx_ratchet_wipe(s->r); free(s->r); }
    for (size_t i = 0; i < s->n_plain; i++) {
        ocx_e2e_wipe(s->plain[i].text, strlen(s->plain[i].text));
        free(s->plain[i].text);
    }
    free(s->plain);
    ocx_e2e_wipe(s, sizeof *s);
}

static void digest_of(const uint8_t *body, size_t len, uint8_t out[16]) {
    uint8_t dg[32];
    mbedtls_sha256(body, len, dg, 0);
    memcpy(out, dg, 16);
}

static const char *plain_find(const oca_pdm_sess *s, const uint8_t dg[16]) {
    for (size_t i = s->n_plain; i-- > 0; )
        if (memcmp(s->plain[i].digest, dg, 16) == 0) return s->plain[i].text;
    return NULL;
}

static void plain_keep(oca_pdm_sess *s, const uint8_t dg[16], const char *text, size_t len) {
    if (s->n_plain == s->cap_plain) {
        size_t nc = s->cap_plain ? s->cap_plain * 2 : 64;
        oca_pdm_plain *g = realloc(s->plain, nc * sizeof *g);
        if (!g) return;
        s->plain = g; s->cap_plain = nc;
    }
    char *t = malloc(len + 1);
    if (!t) return;
    memcpy(t, text, len); t[len] = '\0';
    memcpy(s->plain[s->n_plain].digest, dg, 16);
    s->plain[s->n_plain++].text = t;
}

static oca_pdm_sess *by_id(oca_pdm *d, uint64_t id) {
    if (!id) return NULL;
    for (int i = 0; i < OCA_PDM_CLIENT_MAX; i++) if (d->s[i].used && d->s[i].id == id) return &d->s[i];
    return NULL;
}

static oca_pdm_sess *new_sess(oca_pdm *d) {
    for (int i = 0; i < OCA_PDM_CLIENT_MAX; i++)
        if (!d->s[i].used) { memset(&d->s[i], 0, sizeof d->s[i]); d->s[i].used = 1; return &d->s[i]; }
    return NULL;
}

static int ensure_key(oca_pdm *d) {
    if (d->have_key) return 0;
    if (oca_store_device_key(d->store, d->workspace[0] ? d->workspace : NULL, d->sk, d->pk) < 0) return -1;
    d->have_key = 1;
    return 0;
}

static void emit(oca_queue *to_ui, int kind, uint64_t id, uint64_t peer, const char *body, size_t body_len,
                 uint8_t reason, const char *safety) {
    oca_ev *e = oca_ev_new(OCA_EV_PDM);
    if (!e) return;
    e->pdm_kind = (uint8_t)kind;
    e->channel_id = id;
    e->user_id = peer;
    e->pdm_reason = reason;
    if (safety) snprintf(e->pdm_safety, sizeof e->pdm_safety, "%s", safety);
    if (body) {
        e->body = malloc(body_len + 1);
        if (e->body) { memcpy(e->body, body, body_len); e->body[body_len] = '\0'; }
    }
    oca_queue_push(to_ui, e);
}

static void send_end(uint64_t id, uint8_t reason, oca_pdm_write write, void *wctx) {
    uint8_t buf[64]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_pdm_end e = { id, reason };
    if (write && ocw_encode_pdm_end(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) write(wctx, buf, w.len);
}

/* End a session here: the daemon and the other side are told `wire` (0: they
 * already know), the UI `reason`. */
static void finish(oca_pdm_sess *s, uint8_t wire, uint8_t reason, oca_pdm_write write, void *wctx, oca_queue *to_ui) {
    if (wire && s->id) send_end(s->id, wire, write, wctx);
    emit(to_ui, OCA_PDM_EV_ENDED, s->id, s->peer, NULL, 0, reason, NULL);
    sess_free(s);
}

void oca_pdm_safety_words(uint64_t user_a, const uint8_t pk_a[32], uint64_t user_b, const uint8_t pk_b[32],
                         char out[OCA_PDM_SAFETY_LEN]) {
    /* In a fixed order, so both devices compute the same: the lower user id first. */
    uint8_t in[1 + 2 * (8 + 32)], dg[64];
    const uint8_t *k1 = pk_a, *k2 = pk_b;
    uint64_t u1 = user_a, u2 = user_b;
    if (user_b < user_a) { u1 = user_b; u2 = user_a; k1 = pk_b; k2 = pk_a; }
    for (int i = 0; i < 8; i++) { in[1 + i] = (uint8_t)(u1 >> (56 - 8 * i)); in[41 + i] = (uint8_t)(u2 >> (56 - 8 * i)); }
    memcpy(in + 9, k1, 32);
    memcpy(in + 49, k2, 32);
    in[0] = 0; mbedtls_sha256(in, sizeof in, dg, 0);
    in[0] = 1; mbedtls_sha256(in, sizeof in, dg + 32, 0);
    /* Each word is the next 13 bits of the digest, most significant first, kept
     * when below the list's 7,776 and passed over otherwise: no word likelier
     * than another. The 512 bits hold 39 draws, and seven are needed; a digest
     * that ran out (about one in 10^20) would start again from its own hash. */
    size_t n = 0;
    int words = 0;
    out[0] = '\0';
    while (words < OCA_PDM_SAFETY_WORDS) {
        for (int bit = 0; bit + 13 <= 512 && words < OCA_PDM_SAFETY_WORDS; bit += 13) {
            unsigned v = 0;
            for (int k = 0; k < 13; k++) {
                int b = bit + k;
                v = v << 1 | ((dg[b >> 3] >> (7 - (b & 7))) & 1u);
            }
            if (v >= OCA_EFF_WORDS) continue;
            n += (size_t)snprintf(out + n, OCA_PDM_SAFETY_LEN - n, words ? " %s" : "%s", oca_eff_words[v]);
            words++;
        }
        if (words < OCA_PDM_SAFETY_WORDS) mbedtls_sha256(dg, sizeof dg, dg, 0);   /* never in practice */
    }
}

void oca_pdm_authed(oca_pdm *d, uint64_t self, oca_store *store, const char *workspace) {
    d->self = self;
    d->store = store;
    snprintf(d->workspace, sizeof d->workspace, "%s", workspace ? workspace : "");
}

/* The handshake is done: start the ratchet, and hold the other device to the key
 * remembered for that person. */
static void announce(oca_pdm *d, oca_pdm_sess *s, oca_queue *to_ui);
static int open_session(oca_pdm *d, oca_pdm_sess *s, oca_pdm_write write, void *wctx, oca_queue *to_ui) {
    ocx_noise_result res;
    if (ocx_noise_xx_split(&s->hs, &res) != 0) return -1;
    s->r = calloc(1, sizeof *s->r);
    int rc = !s->r ? -1
           : s->initiator ? ocx_ratchet_init_alice(s->r, res.rk, res.bob_pk, res.hh)
                          : ocx_ratchet_init_bob(s->r, res.rk, res.bob_sk, res.bob_pk, res.hh);
    memcpy(s->peer_pk, res.rs, sizeof s->peer_pk);
    ocx_e2e_wipe(&res, sizeof res);
    if (rc != 0) return -1;
    s->opened_ms = oca_model_now_ms();

    /* The opener speaks first, with nothing: the ratchet's first message, which
     * the other side needs before it can answer. */
    if (s->initiator) {
        uint8_t hdr[OCX_RATCHET_HEADERLEN], ct[OCX_RATCHET_TAGLEN];
        if (ocx_ratchet_encrypt(s->r, NULL, 0, hdr, ct) != 0) return -1;
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        ocw_pdm_msg m = { s->id, { hdr, sizeof hdr }, { ct, sizeof ct } };
        if (ocw_encode_pdm_msg(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_SEND, &m) != OCW_OK || write(wctx, buf, w.len) != 0) return -1;
    }

    if (!s->initiator) { s->state = S_STARTING; return 0; }
    announce(d, s, to_ui);
    return 0;
}


void oca_pdm_channel(oca_pdm *d, uint64_t channel_id, int e2e) {
    if (!channel_id || !e2e || oca_pdm_is_e2e(d, channel_id)) return;
    if (d->n_e2e == OCA_PDM_E2E_MAX) {   /* the oldest goes: it is closed long since */
        memmove(d->e2e, d->e2e + 1, (OCA_PDM_E2E_MAX - 1) * sizeof d->e2e[0]);
        d->n_e2e--;
    }
    d->e2e[d->n_e2e++] = channel_id;
}

int oca_pdm_is_e2e(const oca_pdm *d, uint64_t channel_id) {
    for (size_t i = 0; channel_id && i < d->n_e2e; i++) if (d->e2e[i] == channel_id) return 1;
    return 0;
}

int oca_pdm_holds(const oca_pdm *d, uint64_t channel_id) {
    for (int i = 0; channel_id && i < OCA_PDM_CLIENT_MAX; i++)
        if (d->s[i].used && d->s[i].id == channel_id && d->s[i].state != S_INVITED) return 1;
    return 0;
}

char *oca_pdm_seal(oca_pdm *d, uint64_t channel_id, const char *text) {
    oca_pdm_sess *s = by_id(d, channel_id);
    size_t len = text ? strlen(text) : 0;
    if (!s || s->state != S_OPEN || !s->r || len == 0 || len > OCA_PDM_MAX_TEXT) return NULL;
    size_t raw_len = OCX_RATCHET_HEADERLEN + len + OCX_RATCHET_TAGLEN;
    uint8_t *raw = malloc(raw_len);
    size_t cap = SEAL_PREFIX_LEN + 4 * ((raw_len + 2) / 3) + 1, olen = 0;
    char *out = malloc(cap);
    int ok = raw && out &&
             ocx_ratchet_encrypt(s->r, (const uint8_t *)text, len, raw, raw + OCX_RATCHET_HEADERLEN) == 0 &&
             mbedtls_base64_encode((unsigned char *)out + SEAL_PREFIX_LEN, cap - SEAL_PREFIX_LEN, &olen, raw, raw_len) == 0;
    if (raw) { ocx_e2e_wipe(raw, raw_len); free(raw); }
    if (!ok) { free(out); return NULL; }
    memcpy(out, SEAL_PREFIX, SEAL_PREFIX_LEN);
    out[SEAL_PREFIX_LEN + olen] = '\0';
    uint8_t dg[16];
    digest_of((const uint8_t *)out, SEAL_PREFIX_LEN + olen, dg);
    plain_keep(s, dg, text, len);   /* for when it comes back: it cannot be opened here */
    s->msgs++;
    return out;
}

char *oca_pdm_unseal(oca_pdm *d, uint64_t channel_id, const uint8_t *body, size_t len) {
    if (!len) return strdup("");
    oca_pdm_sess *s = by_id(d, channel_id);
    uint8_t dg[16];
    digest_of(body, len, dg);
    const char *had = s ? plain_find(s, dg) : NULL;
    if (had) return strdup(had);
    if (!s || !s->r || (s->state != S_OPEN && s->state != S_HELD) ||
        len <= SEAL_PREFIX_LEN || memcmp(body, SEAL_PREFIX, SEAL_PREFIX_LEN) != 0)
        return strdup(OCA_PDM_UNREADABLE);
    size_t cap = (len - SEAL_PREFIX_LEN) / 4 * 3 + 3, rl = 0;
    uint8_t *raw = malloc(cap);
    char *pt = NULL;
    if (raw && mbedtls_base64_decode(raw, cap, &rl, body + SEAL_PREFIX_LEN, len - SEAL_PREFIX_LEN) == 0 &&
        rl >= OCX_RATCHET_HEADERLEN + OCX_RATCHET_TAGLEN && rl - OCX_RATCHET_HEADERLEN - OCX_RATCHET_TAGLEN <= OCA_PDM_MAX_TEXT) {
        size_t n = rl - OCX_RATCHET_HEADERLEN - OCX_RATCHET_TAGLEN;
        pt = malloc(n + 1);
        if (pt && ocx_ratchet_decrypt(s->r, raw, raw + OCX_RATCHET_HEADERLEN, rl - OCX_RATCHET_HEADERLEN, (uint8_t *)pt) == 0) {
            pt[n] = '\0';
            if (strlen(pt) != n) { ocx_e2e_wipe(pt, n); free(pt); pt = NULL; }   /* text has no NUL */
            else { plain_keep(s, dg, pt, n); s->msgs++; }
        } else if (pt) { ocx_e2e_wipe(pt, n); free(pt); pt = NULL; }
    }
    if (raw) { ocx_e2e_wipe(raw, cap); free(raw); }
    return pt ? pt : strdup(OCA_PDM_UNREADABLE);
}

/* The session can be used: said, with its safety words, or held when the other
 * device's key is not the one remembered for this person. */
static void announce(oca_pdm *d, oca_pdm_sess *s, oca_queue *to_ui) {
    uint8_t dg[32], fp[OCA_STORE_PEER_FP];
    mbedtls_sha256(s->peer_pk, sizeof s->peer_pk, dg, 0);
    memcpy(fp, dg, sizeof fp);
    char safety[OCA_PDM_SAFETY_LEN];
    oca_pdm_safety_words(d->self, d->pk, s->peer, s->peer_pk, safety);
    int known = oca_store_peer_check(d->store, d->workspace[0] ? d->workspace : NULL, s->peer, fp);
    s->state = known == 2 ? S_HELD : S_OPEN;
    emit(to_ui, s->state == S_HELD ? OCA_PDM_EV_KEY_CHANGED : OCA_PDM_EV_OPEN, s->id, s->peer, NULL, 0, 0, safety);
}

int oca_pdm_frame(oca_pdm *d, uint16_t type, ocw_rbuf *p, oca_pdm_write write, void *wctx, oca_queue *to_ui) {
    if (type < OCW_MSG_PDM_OPEN || type > OCW_MSG_PDM_END) return 0;
    uint8_t buf[OCW_PDM_MAX_HS + 64], pl[64];
    size_t n, pn;
    ocw_wbuf w;

    if (type == OCW_MSG_PDM_OPENED) {
        ocw_pdm_opened op;
        if (ocw_decode_pdm_opened(p, &op) != OCW_OK) return -1;
        for (int i = 0; i < OCA_PDM_CLIENT_MAX; i++) {
            oca_pdm_sess *s = &d->s[i];
            if (s->used && s->state == S_OPENING && s->id == 0 && s->peer == op.peer) {
                s->id = op.pdm_id;
                oca_pdm_channel(d, s->id, 1);
                emit(to_ui, OCA_PDM_EV_OPENING, s->id, s->peer, NULL, 0, 0, NULL);
                break;
            }
        }
        return 1;
    }
    if (type == OCW_MSG_PDM_INVITE) {
        ocw_pdm_invite inv;
        if (ocw_decode_pdm_invite(p, &inv) != OCW_OK) return -1;
        if (by_id(d, inv.pdm_id)) return 1;            /* shown again after a reconnect */
        oca_pdm_sess *s = new_sess(d);
        if (!s) { send_end(inv.pdm_id, OCW_PDM_END_DECLINED, write, wctx); return 1; }
        s->id = inv.pdm_id; s->peer = inv.from; s->initiator = 0; s->state = S_INVITED;
        oca_pdm_channel(d, s->id, 1);
        memcpy(s->hs1, inv.hs.ptr, inv.hs.len); s->hs1_len = inv.hs.len;
        emit(to_ui, OCA_PDM_EV_INVITED, s->id, s->peer, NULL, 0, 0, NULL);
        return 1;
    }
    if (type == OCW_MSG_PDM_HS_FOR) {
        ocw_pdm_hs h;
        if (ocw_decode_pdm_hs(p, &h) != OCW_OK) return -1;
        oca_pdm_sess *s = by_id(d, h.pdm_id);
        if (!s) { send_end(h.pdm_id, OCW_PDM_END_LOST, write, wctx); return 1; }
        int ok = -1;
        if (s->initiator && s->state == S_OPENING) {
            ok = ocx_noise_xx_read(&s->hs, h.hs.ptr, h.hs.len, pl, sizeof pl, &pn) == 0
              && ocx_noise_xx_write(&s->hs, NULL, 0, buf, sizeof buf, &n) == 0 ? 0 : -1;
            if (ok == 0) {
                ocw_wbuf_init(&w, buf + n, sizeof buf - n);
                ocw_pdm_hs out = { s->id, { buf, n } };
                ok = ocw_encode_pdm_hs(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_HS, &out) == OCW_OK
                  && write(wctx, buf + n, w.len) == 0 ? 0 : -1;
            }
        } else if (!s->initiator && s->state == S_ANSWERED) {
            ok = ocx_noise_xx_read(&s->hs, h.hs.ptr, h.hs.len, pl, sizeof pl, &pn);
        }
        if (ok == 0) ok = open_session(d, s, write, wctx, to_ui);
        if (ok != 0) finish(s, OCW_PDM_END_LOST, OCW_PDM_END_LOST, write, wctx, to_ui);
        return 1;
    }
    if (type == OCW_MSG_PDM_MSG) {
        /* The opener's first message, empty, over the handshake's own relay:
         * it starts this side's ratchet, after which it can send too. */
        ocw_pdm_msg m;
        if (ocw_decode_pdm_msg(p, &m) != OCW_OK) return -1;
        oca_pdm_sess *s = by_id(d, m.pdm_id);
        if (!s || !s->r) { send_end(m.pdm_id, OCW_PDM_END_LOST, write, wctx); if (s) finish(s, 0, OCW_PDM_END_LOST, write, wctx, to_ui); return 1; }
        if (s->state != S_STARTING || m.ct.len != OCX_RATCHET_TAGLEN) return 1;
        uint8_t pt[1];
        if (ocx_ratchet_decrypt(s->r, m.header.ptr, m.ct.ptr, m.ct.len, pt) != 0) {
            finish(s, OCW_PDM_END_LOST, OCW_PDM_END_LOST, write, wctx, to_ui);
            return 1;
        }
        announce(d, s, to_ui);
        return 1;
    }
    if (type == OCW_MSG_PDM_END) {
        ocw_pdm_end e;
        if (ocw_decode_pdm_end(p, &e) != OCW_OK) return -1;
        oca_pdm_sess *s = by_id(d, e.pdm_id);
        if (!s && e.pdm_id == 0)   /* an open refused before it was named: the one waiting */
            for (int i = 0; i < OCA_PDM_CLIENT_MAX && !s; i++)
                if (d->s[i].used && d->s[i].state == S_OPENING && d->s[i].id == 0) s = &d->s[i];
        if (s) finish(s, 0, e.reason, write, wctx, to_ui);
        return 1;
    }
    return 0;   /* the client-to-server types arriving here are not for it */
}

void oca_pdm_command(oca_pdm *d, const oca_cmd *c, oca_pdm_write write, void *wctx, oca_queue *to_ui) {
    uint8_t buf[OCW_MAX_FRAME_SIZE < 1024 ? OCW_MAX_FRAME_SIZE : 1024], hs[OCW_PDM_MAX_HS], pl[64];
    size_t n, pn;
    ocw_wbuf w;

    if (c->type == OCA_CMD_PDM_OPEN) {
        uint64_t peer = c->channel_id;
        for (int i = 0; i < OCA_PDM_CLIENT_MAX; i++)   /* one waiting to be named at a time */
            if (d->s[i].used && d->s[i].state == S_OPENING && d->s[i].id == 0) return;
        oca_pdm_sess *s = (d->enabled && peer && peer != d->self && ensure_key(d) == 0) ? new_sess(d) : NULL;
        if (!s) { emit(to_ui, OCA_PDM_EV_ENDED, 0, peer, NULL, 0, OCW_PDM_END_REFUSED, NULL); return; }
        s->peer = peer; s->initiator = 1; s->state = S_OPENING;
        uint8_t pro[64];
        size_t pro_len = prologue(d->self, peer, pro);
        ocw_wbuf_init(&w, buf, sizeof buf);
        int ok = ocx_noise_xx_init(&s->hs, 1, pro, pro_len, d->sk) == 0
              && ocx_noise_xx_write(&s->hs, NULL, 0, hs, sizeof hs, &n) == 0;
        if (ok) {
            ocw_pdm_open op = { peer, { hs, n } };
            ok = ocw_encode_pdm_open(&w, OCW_PROTOCOL_VERSION, &op) == OCW_OK && write(wctx, buf, w.len) == 0;
        }
        if (!ok) finish(s, 0, OCW_PDM_END_REFUSED, write, wctx, to_ui);
        return;
    }

    oca_pdm_sess *s = by_id(d, c->channel_id);
    if (!s) return;
    if (c->type == OCA_CMD_PDM_ACCEPT && s->state == S_INVITED) {
        uint8_t pro[64];
        size_t pro_len = prologue(s->peer, d->self, pro);
        int ok = ensure_key(d) == 0
              && ocx_noise_xx_init(&s->hs, 0, pro, pro_len, d->sk) == 0
              && ocx_noise_xx_read(&s->hs, s->hs1, s->hs1_len, pl, sizeof pl, &pn) == 0
              && ocx_noise_xx_write(&s->hs, NULL, 0, hs, sizeof hs, &n) == 0;
        if (ok) {
            ocw_wbuf_init(&w, buf, sizeof buf);
            ocw_pdm_hs out = { s->id, { hs, n } };
            ok = ocw_encode_pdm_hs(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_HS, &out) == OCW_OK && write(wctx, buf, w.len) == 0;
        }
        if (!ok) { finish(s, OCW_PDM_END_DECLINED, OCW_PDM_END_LOST, write, wctx, to_ui); return; }
        s->state = S_ANSWERED;
        emit(to_ui, OCA_PDM_EV_OPENING, s->id, s->peer, NULL, 0, 0, NULL);
        return;
    }
    if (c->type == OCA_CMD_PDM_DECLINE && s->state == S_INVITED) {
        finish(s, OCW_PDM_END_DECLINED, OCW_PDM_END_DECLINED, write, wctx, to_ui);
        return;
    }
    if (c->type == OCA_CMD_PDM_TRUST && s->state == S_HELD) {
        uint8_t dg[32];
        mbedtls_sha256(s->peer_pk, sizeof s->peer_pk, dg, 0);
        oca_store_peer_accept(d->store, d->workspace[0] ? d->workspace : NULL, s->peer, dg);
        s->state = S_OPEN;
        char safety[OCA_PDM_SAFETY_LEN];
        oca_pdm_safety_words(d->self, d->pk, s->peer, s->peer_pk, safety);
        emit(to_ui, OCA_PDM_EV_OPEN, s->id, s->peer, NULL, 0, 0, safety);
        return;
    }
    if (c->type == OCA_CMD_PDM_CLOSE) {
        finish(s, s->state == S_INVITED ? OCW_PDM_END_DECLINED : OCW_PDM_END_CLOSED, OCW_PDM_END_CLOSED, write, wctx, to_ui);
        return;
    }
}

void oca_pdm_tick(oca_pdm *d, uint64_t now_ms, oca_pdm_write write, void *wctx, oca_queue *to_ui) {
    for (int i = 0; i < OCA_PDM_CLIENT_MAX; i++) {
        oca_pdm_sess *s = &d->s[i];
        if (!s->used || !s->r) continue;
        if (s->msgs >= OCA_PDM_LIMIT_MSGS || (s->opened_ms && now_ms - s->opened_ms >= OCA_PDM_LIMIT_MS))
            finish(s, OCW_PDM_END_CLOSED, OCW_PDM_END_CLOSED, write, wctx, to_ui);
    }
}

void oca_pdm_quit(oca_pdm *d, oca_pdm_write write, void *wctx) {
    for (int i = 0; i < OCA_PDM_CLIENT_MAX; i++)
        if (d->s[i].used && d->s[i].id)
            send_end(d->s[i].id, d->s[i].state == S_INVITED ? OCW_PDM_END_DECLINED : OCW_PDM_END_CLOSED, write, wctx);
}

void oca_pdm_free(oca_pdm *d) {
    for (int i = 0; i < OCA_PDM_CLIENT_MAX; i++) if (d->s[i].used) sess_free(&d->s[i]);
    ocx_e2e_wipe(d, sizeof *d);
}
