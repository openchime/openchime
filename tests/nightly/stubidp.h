/* The driver's OpenID provider (docs/details/TESTING.md §2.2c): an
 * organization's own sign-in provider, directly connected to the daemon by
 * OPENCHIME_OIDC_CONNECT_n (SSO.md). It serves, over TLS for its name
 * (`idp.example.test`, the test PKI's root in OPENCHIME_EXTRA_CA, reached
 * through the harness's resolver), what a provider serves:
 *
 *   /.well-known/openid-configuration  its issuer and endpoints;
 *   /jwks                              its keys: ES256, RS256 and PS256 (one
 *                                      RSA key for both), each with its kid;
 *   /authorize                         the person's browser arrives here and
 *                                      is sent straight back to the redirect
 *                                      with a code and the state, signed in
 *                                      as the person the flow named;
 *   /token                             the code (and its PKCE verifier)
 *                                      exchanged for an ID token.
 *
 * The flow chooses who signs in (stub_idp_person), the claims beside them --
 * Google's `hd`, Microsoft's `tid`, `oid` and `xms_edov`, whether the email is
 * verified and in which form -- and how the token is signed: its algorithm,
 * a key the provider has not published (to see the daemon fetch the keys
 * again), a weak key, or claims gone wrong (issuer, audience, nonce, time).
 * Every request is recorded (stubhttp.h). Header-only. */
#ifndef OC_NIGHTLY_STUBIDP_H
#define OC_NIGHTLY_STUBIDP_H

#include "stubhttp.h"
#include "stubcentral.h"   /* stub_pct_decode, stub_json_str, stub_b64url_decode */
#include "issuer.h"
#include "testpki.h"

#include <mbedtls/rsa.h>

enum { STUB_IDP_ES256 = 0, STUB_IDP_RS256, STUB_IDP_PS256, STUB_IDP_UNPUBLISHED, STUB_IDP_WEAK };

typedef struct {
    stub_http      *http;
    char            dir[256], ca_path[400];
    char            issuer[160];          /* https://idp.example.test:<port>, or a named provider's */
    char            host[96], prefix[64]; /* its name, and the path its issuer has */
    int             port;
    oc_issuer       ec;                   /* the ES256 key */
    oc_issuer       other;                /* a key never published */
    mbedtls_pk_context rsa;               /* RS256 and PS256 */
    mbedtls_pk_context weak;              /* a 1024-bit RSA key */
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context rng;
    pthread_mutex_t mu;
    uint64_t        now_ms;
    char            client_id[96];
    /* the person, and the token's shape */
    char            sub[128], email[256], name[128], extra[512];
    int             verified;             /* 1 true, 2 "true" as a string, 0 false */
    int             alg;
    char            bad[32];              /* "iss", "aud", "nonce", "exp", "sub" -- the claim to spoil */
    /* the codes handed out: their nonce and challenge */
    struct { char code[48]; char nonce[256]; char challenge[128]; int used; } codes[32];
    int             n_codes, keys_fetched;
} stub_idp;

/* RSA public numbers as JWK members. */
static inline void stub_idp_rsa_jwk(mbedtls_pk_context *pk, const char *kid, const char *alg, char *out, size_t cap) {
    mbedtls_rsa_context *r = mbedtls_pk_rsa(*pk);
    uint8_t n[512], e[8];
    size_t nl = mbedtls_rsa_get_len(r);
    mbedtls_mpi N, E;
    mbedtls_mpi_init(&N); mbedtls_mpi_init(&E);
    mbedtls_rsa_export(r, &N, NULL, NULL, NULL, &E);
    mbedtls_mpi_write_binary(&N, n, nl);
    size_t el = mbedtls_mpi_size(&E);
    mbedtls_mpi_write_binary(&E, e, el);
    mbedtls_mpi_free(&N); mbedtls_mpi_free(&E);
    char nb[800], eb[16];
    oc_b64url_encode(n, nl, nb);
    oc_b64url_encode(e, el, eb);
    snprintf(out, cap, "{\"kty\":\"RSA\",\"kid\":\"%s\",\"alg\":\"%s\",\"use\":\"sig\",\"n\":\"%s\",\"e\":\"%s\"}", kid, alg, nb, eb);
}

/* `payload` signed: compact JWS into `out`. */
static inline void stub_idp_sign(stub_idp *s, const char *payload, char *out, size_t cap) {
    (void)cap;
    char hdr[256];
    const char *kid = s->alg == STUB_IDP_RS256 ? "rsa-1" : s->alg == STUB_IDP_PS256 ? "rsa-1" :
                      s->alg == STUB_IDP_UNPUBLISHED ? "ec-unpublished" : s->alg == STUB_IDP_WEAK ? "rsa-weak" : "ec-1";
    const char *alg = s->alg == STUB_IDP_RS256 || s->alg == STUB_IDP_WEAK ? "RS256" : s->alg == STUB_IDP_PS256 ? "PS256" : "ES256";
    snprintf(hdr, sizeof hdr, "{\"alg\":\"%s\",\"typ\":\"JWT\",\"kid\":\"%s\"}", alg, kid);
    if (s->alg == STUB_IDP_ES256) { oc_issuer_mint(&s->ec, hdr, payload, out); return; }
    if (s->alg == STUB_IDP_UNPUBLISHED) { oc_issuer_mint(&s->other, hdr, payload, out); return; }
    size_t o = oc_b64url_encode((const uint8_t *)hdr, strlen(hdr), out);
    out[o++] = '.';
    o += oc_b64url_encode((const uint8_t *)payload, strlen(payload), out + o);
    uint8_t hash[32], sig[512];
    size_t sl = 0;
    mbedtls_sha256((const unsigned char *)out, o, hash, 0);
    mbedtls_pk_context *pk = s->alg == STUB_IDP_WEAK ? &s->weak : &s->rsa;
    mbedtls_rsa_context *r = mbedtls_pk_rsa(*pk);
    if (s->alg == STUB_IDP_PS256) {
        mbedtls_rsa_set_padding(r, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA256);
        mbedtls_rsa_rsassa_pss_sign(r, mbedtls_ctr_drbg_random, &s->rng, MBEDTLS_MD_SHA256, 32, hash, sig);
        sl = mbedtls_rsa_get_len(r);
        mbedtls_rsa_set_padding(r, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
    } else {
        mbedtls_rsa_pkcs1_sign(r, mbedtls_ctr_drbg_random, &s->rng, MBEDTLS_MD_SHA256, 32, hash, sig);
        sl = mbedtls_rsa_get_len(r);
    }
    out[o++] = '.';
    o += oc_b64url_encode(sig, sl, out + o);
    out[o] = '\0';
}

static inline void stub_idp_handle(void *ctx, const stub_req *rq0, stub_resp *rs) {
    stub_idp *s = ctx;
    const char *J = "application/json";
    /* The issuer's own path (Microsoft's /<tenant>/v2.0) is where its endpoints live. */
    stub_req local = *rq0;
    const stub_req *rq = &local;
    size_t pl0 = strlen(s->prefix);
    if (pl0 && !strncmp(rq0->path, s->prefix, pl0)) snprintf(local.path, sizeof local.path, "%s", rq0->path + pl0);
    pthread_mutex_lock(&s->mu);
    if (stub_req_is(rq, "GET", "/.well-known/openid-configuration")) {
        stub_resp_text(rs, 200, J, "{\"issuer\":\"%s\",\"authorization_endpoint\":\"%s/authorize\",\"token_endpoint\":\"%s/token\","
                       "\"jwks_uri\":\"%s/jwks\",\"id_token_signing_alg_values_supported\":[\"ES256\",\"RS256\",\"PS256\"]}",
                       s->issuer, s->issuer, s->issuer, s->issuer);
    } else if (stub_req_is(rq, "GET", "/jwks")) {
        s->keys_fetched++;
        mbedtls_ecp_keypair *kp = mbedtls_pk_ec(s->ec.key);
        uint8_t pt[65]; size_t pl = 0;
        mbedtls_ecp_point_write_binary(&kp->MBEDTLS_PRIVATE(grp), &kp->MBEDTLS_PRIVATE(Q), MBEDTLS_ECP_PF_UNCOMPRESSED, &pl, pt, sizeof pt);
        char x[64], y[64], rsa[1400], weak[900];
        oc_b64url_encode(pt + 1, 32, x);
        oc_b64url_encode(pt + 33, 32, y);
        stub_idp_rsa_jwk(&s->rsa, "rsa-1", "RS256", rsa, sizeof rsa);
        stub_idp_rsa_jwk(&s->weak, "rsa-weak", "RS256", weak, sizeof weak);
        stub_resp_text(rs, 200, J, "{\"keys\":[{\"kty\":\"EC\",\"crv\":\"P-256\",\"kid\":\"ec-1\",\"alg\":\"ES256\",\"use\":\"sig\",\"x\":\"%s\",\"y\":\"%s\"},%s,%s]}",
                       x, y, rsa, weak);
    } else if (stub_req_is(rq, "GET", "/authorize")) {
        char raw[2048], ru[2048] = "", state[512] = "", nonce[256] = "", ch[128] = "", cid[128] = "";
        if (stub_req_query(rq, "redirect_uri", raw, sizeof raw)) stub_pct_decode(raw, ru, sizeof ru);
        if (stub_req_query(rq, "state", raw, sizeof raw)) stub_pct_decode(raw, state, sizeof state);
        if (stub_req_query(rq, "nonce", raw, sizeof raw)) stub_pct_decode(raw, nonce, sizeof nonce);
        if (stub_req_query(rq, "code_challenge", raw, sizeof raw)) stub_pct_decode(raw, ch, sizeof ch);
        if (stub_req_query(rq, "client_id", raw, sizeof raw)) stub_pct_decode(raw, cid, sizeof cid);
        if (strcmp(cid, s->client_id) || s->n_codes >= 32) stub_resp_text(rs, 400, "text/plain", "unknown client");
        else {
            int i = s->n_codes++;
            snprintf(s->codes[i].code, sizeof s->codes[i].code, "harness-code-%d", i);
            snprintf(s->codes[i].nonce, sizeof s->codes[i].nonce, "%s", nonce);
            snprintf(s->codes[i].challenge, sizeof s->codes[i].challenge, "%s", ch);
            char st[1200];
            size_t o = 0;
            for (const char *p = state; *p && o + 4 < sizeof st; p++) {
                if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr("-_.~", *p)) st[o++] = *p;
                else o += (size_t)snprintf(st + o, sizeof st - o, "%%%02X", (unsigned char)*p);
            }
            st[o] = '\0';
            stub_resp_header(rs, "Location: %s%ccode=%s&state=%s", ru, strchr(ru, '?') ? '&' : '?', s->codes[i].code, st);
            stub_resp_text(rs, 302, "text/html", "");
        }
    } else if (stub_req_is(rq, "POST", "/token")) {
        const char *b = rq->body ? rq->body : "";
        char code[64] = "", ver[256] = "";
        const char *k = strstr(b, "code=");
        if (k) snprintf(code, sizeof code, "%.*s", (int)strcspn(k + 5, "&"), k + 5);
        k = strstr(b, "code_verifier=");
        if (k) snprintf(ver, sizeof ver, "%.*s", (int)strcspn(k + 14, "&"), k + 14);
        int hit = -1;
        for (int i = 0; i < s->n_codes; i++) if (!strcmp(s->codes[i].code, code) && !s->codes[i].used) hit = i;
        uint8_t h[32]; char hb[64];
        mbedtls_sha256((const unsigned char *)ver, strlen(ver), h, 0);
        oc_b64url_encode(h, 32, hb);
        hb[43] = '\0';
        if (hit < 0 || strcmp(hb, s->codes[hit].challenge)) stub_resp_text(rs, 400, J, "{\"error\":\"invalid_grant\"}");
        else {
            s->codes[hit].used = 1;
            unsigned long long iat = s->now_ms / 1000u;
            char pl[2048];
            const char *bad = s->bad;
            snprintf(pl, sizeof pl,
                     "{\"iss\":\"%s\",\"aud\":\"%s\",\"sub\":\"%s\",\"nonce\":\"%s\",\"iat\":%llu,\"exp\":%llu%s%s%s%s%s%s%s%s%s%s}",
                     !strcmp(bad, "iss") ? "https://elsewhere.example.test" : s->issuer,
                     !strcmp(bad, "aud") ? "someone-else" : s->client_id,
                     !strcmp(bad, "sub") ? "" : s->sub,
                     !strcmp(bad, "nonce") ? "a-different-nonce" : s->codes[hit].nonce,
                     iat, !strcmp(bad, "exp") ? iat - 120 : iat + 600,
                     s->email[0] ? ",\"email\":\"" : "", s->email[0] ? s->email : "", s->email[0] ? "\"" : "",
                     s->verified == 1 ? ",\"email_verified\":true" : s->verified == 2 ? ",\"email_verified\":\"true\"" : ",\"email_verified\":false",
                     s->name[0] ? ",\"name\":\"" : "", s->name[0] ? s->name : "", s->name[0] ? "\"" : "",
                     s->extra[0] ? "," : "", s->extra, "");
            char tok[4096];
            stub_idp_sign(s, pl, tok, sizeof tok);
            stub_resp_text(rs, 200, J, "{\"access_token\":\"harness\",\"token_type\":\"Bearer\",\"id_token\":\"%s\"}", tok);
        }
    } else {
        stub_resp_text(rs, 404, J, "{}");
    }
    pthread_mutex_unlock(&s->mu);
}

/* A provider for `client_id` at `host` (its certificate's name; a name ending
 * .test is given its port in the issuer, any other is the provider's own, on
 * 443 as the resolver maps it) with its issuer's path `prefix` ("" or, as
 * Microsoft's, "/<tenant>/v2.0"). NULL when it could not start. */
static inline stub_idp *stub_idp_start_at(const char *client_id, const char *host, const char *prefix) {
    stub_idp *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    pthread_mutex_init(&s->mu, NULL);
    s->now_ms = UI_T0;
    s->verified = 1;
    snprintf(s->client_id, sizeof s->client_id, "%s", client_id);
    mbedtls_entropy_init(&s->ent);
    mbedtls_ctr_drbg_init(&s->rng);
    mbedtls_pk_init(&s->rsa);
    mbedtls_pk_init(&s->weak);
    char cert[400], key[400];
    testpki pki;
    char chain[9000], kpem[4096];
    int ok = oc_issuer_init(&s->ec, "idp-ec-harness") == 0 && oc_issuer_init(&s->other, "idp-unpublished-harness") == 0 &&
             mbedtls_ctr_drbg_seed(&s->rng, oc_issuer_fixed_entropy, NULL, (const unsigned char *)"idp-rsa", 7) == 0 &&
             mbedtls_pk_setup(&s->rsa, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) == 0 &&
             mbedtls_rsa_gen_key(mbedtls_pk_rsa(s->rsa), mbedtls_ctr_drbg_random, &s->rng, 2048, 65537) == 0 &&
             mbedtls_pk_setup(&s->weak, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) == 0 &&
             mbedtls_rsa_gen_key(mbedtls_pk_rsa(s->weak), mbedtls_ctr_drbg_random, &s->rng, 1024, 65537) == 0 &&
             oc_test_mkdtemp("ui-idp", s->dir, sizeof s->dir) == 0 && testpki_init(&pki) == 0;
    if (ok) {
        ok = testpki_leaf(&pki, host, 0, chain, sizeof chain, kpem, sizeof kpem) == 0 &&
             testpki_save(s->dir, "cert.pem", chain, cert, sizeof cert) == 0 &&
             testpki_save(s->dir, "key.pem", kpem, key, sizeof key) == 0 &&
             testpki_save(s->dir, "root.pem", testpki_root_cert(), s->ca_path, sizeof s->ca_path) == 0;
        testpki_free(&pki);
    }
    if (ok) s->http = stub_http_start(stub_idp_handle, s, cert, key);
    if (!ok || !s->http) { free(s); return NULL; }
    s->port = stub_http_port(s->http);
    snprintf(s->host, sizeof s->host, "%s", host);
    snprintf(s->prefix, sizeof s->prefix, "%s", prefix ? prefix : "");
    size_t hl = strlen(host);
    if (hl > 5 && !strcmp(host + hl - 5, ".test"))
        snprintf(s->issuer, sizeof s->issuer, "https://%s:%d%s", host, s->port, s->prefix);
    else snprintf(s->issuer, sizeof s->issuer, "https://%s%s", host, s->prefix);
    return s;
}

static inline stub_idp *stub_idp_start(const char *client_id) { return stub_idp_start_at(client_id, "idp.example.test", ""); }

/* The resolver's entry that reaches it: "<host>=driver:127.0.0.1:<port>". */
static inline void stub_idp_resolve(const stub_idp *s, char *out, size_t cap) {
    snprintf(out, cap, "%s=driver:127.0.0.1:%d", s->host, s->port);
}

static inline const char *stub_idp_issuer(const stub_idp *s) { return s->issuer; }
static inline const char *stub_idp_ca(const stub_idp *s) { return s->ca_path; }
static inline int         stub_idp_port(const stub_idp *s) { return s->port; }

/* Who signs in next, and the claims beside them (`extra`, JSON members, "" for none). */
static inline void stub_idp_person(stub_idp *s, const char *sub, const char *email, const char *name, int verified, const char *extra) {
    pthread_mutex_lock(&s->mu);
    snprintf(s->sub, sizeof s->sub, "%s", sub ? sub : "");
    snprintf(s->email, sizeof s->email, "%s", email ? email : "");
    snprintf(s->name, sizeof s->name, "%s", name ? name : "");
    s->verified = verified;
    snprintf(s->extra, sizeof s->extra, "%s", extra ? extra : "");
    pthread_mutex_unlock(&s->mu);
}

/* How the next token is signed (STUB_IDP_*), and the claim to spoil ("" none). */
static inline void stub_idp_token(stub_idp *s, int alg, const char *bad) {
    pthread_mutex_lock(&s->mu);
    s->alg = alg;
    snprintf(s->bad, sizeof s->bad, "%s", bad ? bad : "");
    pthread_mutex_unlock(&s->mu);
}

static inline void stub_idp_now(stub_idp *s, uint64_t ms) { pthread_mutex_lock(&s->mu); s->now_ms = ms; pthread_mutex_unlock(&s->mu); }
static inline int  stub_idp_count(stub_idp *s, const char *prefix) { return stub_http_count(s->http, prefix); }

static inline void stub_idp_stop(stub_idp *s) {
    if (!s) return;
    stub_http_stop(s->http);
    oc_issuer_free(&s->ec);
    oc_issuer_free(&s->other);
    mbedtls_pk_free(&s->rsa);
    mbedtls_pk_free(&s->weak);
    mbedtls_ctr_drbg_free(&s->rng);
    mbedtls_entropy_free(&s->ent);
    oc_test_rmtree(s->dir);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

#endif /* OC_NIGHTLY_STUBIDP_H */
