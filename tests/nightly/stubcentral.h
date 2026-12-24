/* The driver's central (docs/details/TESTING.md §2.2c): the OpenChime
 * services a box connects to at OPENCHIME_ENROLL_URL, played on loopback over
 * plain http, which the daemon takes for a test's. It answers as central does:
 *
 *   - enrollment: the challenge (404 until the operator has entered the box's
 *     code, stub_central_reserve), the confirmation, and a managed box's claim;
 *   - the address report, and its proof: central POSTs a nonce to the box's
 *     /enroll-proof and checks the signature over it with the enrolled key;
 *   - push and invitation mail, recorded;
 *   - the names a box may have and certificates for them, signed by the test
 *     PKI's root (testpki.h), from the box's CSR;
 *   - the invitations queued for a managed box, and their outcomes;
 *   - release notes, as the flow sets them;
 *   - the sign-in relay: its issuer is <origin>/v1/workspace/oidc, its keys at
 *     .../jwks (ES256, a fixed key), and its authorize page signs in the person
 *     the flow names (single sign-on), or asks for an address and mails it a
 *     code (email-code sign-in), and sends the browser back to the client's
 *     loopback with the token.
 *
 * Any path can be made to answer with a status of the flow's choosing
 * (stub_central_fail), to see the daemon meet an outage. Every request is
 * recorded (stubhttp.h). The time on what it signs is the flow's
 * (stub_central_now), so a token is as fresh as the daemon's held clock says.
 * Header-only. */
#ifndef OC_NIGHTLY_STUBCENTRAL_H
#define OC_NIGHTLY_STUBCENTRAL_H

#include "stubhttp.h"
#include "issuer.h"
#include "testpki.h"

#include <mbedtls/base64.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/x509_csr.h>

#include "ocd/enroll.h"
#include "ocw/central.h"

#define STUB_CENTRAL_FAILS 16

typedef struct {
    stub_http      *http;
    char            url[64];          /* http://127.0.0.1:<port> */
    char            issuer[128];      /* url + OCW_CENTRAL_OIDC */
    oc_issuer       relay;            /* the relay's signing key */
    oc_issuer       next;             /* the key a rotation moves to */
    int             publish_old, publish_next, sign_next;
    char            person_error[64]; /* the relay's page answers with this error instead */
    testpki         pki;
    pthread_mutex_t mu;
    uint64_t        now_ms;           /* the time on what it signs */
    /* enrollment: the box the operator entered the code of */
    char            aud[128], pk_b64[512];
    int             reserved, confirmed, claimed;
    /* the person the next relay sign-in is */
    char            sub[300], email[300], name[700], idp[32];   /* room past the daemon's 256, to see it refuse */
    char            mailed_code[16], mailed_to[256];
    /* the names a box may have, and the release notes */
    char            names[512];
    int             notes_status;
    char            notes_body[4096];
    /* invitations queued for a managed box: id and address, '\n' between */
    char            invites[4096];
    char            stale[512];       /* push tokens to report stale */
    struct { char prefix[128]; int status; } fail[STUB_CENTRAL_FAILS];
    int             daemon_port;      /* where the address proof is asked */
    uint8_t         daemon_fp[32];
    int             proof_ok;         /* the last address proof held */
} stub_central;

/* ---- helpers ---------------------------------------------------------------- */

static inline int stub_b64_std(const uint8_t *in, size_t n, char *out, size_t cap) {
    size_t ol = 0;
    if (mbedtls_base64_encode((unsigned char *)out, cap, &ol, in, n) != 0) return -1;
    out[ol] = '\0';
    return 0;
}

/* The string value of `key` in flat JSON `js`, into `out`; 1 when present. */
static inline int stub_json_str(const char *js, const char *key, char *out, size_t cap) {
    char k[96];
    snprintf(k, sizeof k, "\"%s\"", key);
    const char *p = js ? strstr(js, k) : NULL;
    if (!p) return 0;
    p += strlen(k);
    while (*p == ' ' || *p == ':') p++;
    if (*p != '"') return 0;
    p++;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < cap) {
        if (*p == '\\' && p[1]) p++;
        out[o++] = *p++;
    }
    out[o] = '\0';
    return 1;
}

/* `in` percent-decoded into `out`. */
static inline void stub_pct_decode(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < cap; p++) {
        if (*p == '%' && p[1] && p[2]) {
            char h[3] = { p[1], p[2], 0 };
            out[o++] = (char)strtol(h, NULL, 16);
            p += 2;
        } else out[o++] = *p == '+' ? ' ' : *p;
    }
    out[o] = '\0';
}

/* The fail status the flow set for `path`, or 0. */
static inline int stub_central_failing(stub_central *c, const char *path) {
    int st = 0;
    pthread_mutex_lock(&c->mu);
    for (int i = 0; i < STUB_CENTRAL_FAILS; i++)
        if (c->fail[i].prefix[0] && !strncmp(path, c->fail[i].prefix, strlen(c->fail[i].prefix))) st = c->fail[i].status;
    pthread_mutex_unlock(&c->mu);
    return st;
}

/* A certificate for the public key in DER `csr`, naming every name in
 * `names` (comma- or space-separated), signed by the test root; its chain
 * (leaf, root) PEM into `out`. 0 or -1. */
static inline int stub_issue_from_csr(testpki *pki, const uint8_t *csr, size_t clen, const char *names, char *out, size_t cap) {
    mbedtls_x509_csr req;
    mbedtls_x509_csr_init(&req);
    if (mbedtls_x509_csr_parse_der(&req, csr, clen) != 0) { mbedtls_x509_csr_free(&req); return -1; }
    mbedtls_x509write_cert w;
    mbedtls_x509write_crt_init(&w);
    mbedtls_x509_san_list sans[8];
    memset(sans, 0, sizeof sans);
    char nb[512], first[256] = "";
    snprintf(nb, sizeof nb, "%s", names);
    int n = 0;
    for (char *t = strtok(nb, ", "); t && n < 8; t = strtok(NULL, ", ")) {
        if (!first[0]) snprintf(first, sizeof first, "%s", t);
        sans[n].node.type = MBEDTLS_X509_SAN_DNS_NAME;
        sans[n].node.san.unstructured_name.p = (unsigned char *)t;
        sans[n].node.san.unstructured_name.len = strlen(t);
        if (n) sans[n - 1].next = &sans[n];
        n++;
    }
    static unsigned char serial = 100;
    serial++;
    char subj[300];
    snprintf(subj, sizeof subj, "CN=%s", first[0] ? first : "harness");
    mbedtls_x509write_crt_set_subject_key(&w, &req.pk);
    mbedtls_x509write_crt_set_issuer_key(&w, &pki->key);
    mbedtls_x509write_crt_set_version(&w, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&w, MBEDTLS_MD_SHA256);
    char leaf[4096];
    int rc = (n && mbedtls_x509write_crt_set_subject_alternative_name(&w, sans)) ||
             mbedtls_x509write_crt_set_subject_name(&w, subj) ||
             mbedtls_x509write_crt_set_issuer_name(&w, "CN=Test Root") ||
             mbedtls_x509write_crt_set_serial_raw(&w, &serial, 1) ||
             mbedtls_x509write_crt_set_validity(&w, "20250101000000", "20270101000000") ||
             mbedtls_x509write_crt_set_basic_constraints(&w, 0, -1) ||
             mbedtls_x509write_crt_set_authority_key_identifier(&w) ||        /* as a CA's do: the ARI identifier's half */
             mbedtls_x509write_crt_pem(&w, (unsigned char *)leaf, sizeof leaf, mbedtls_ctr_drbg_random, &pki->rng);
    mbedtls_x509write_crt_free(&w);
    mbedtls_x509_csr_free(&req);
    if (rc) return -1;
    snprintf(out, cap, "%s%s", leaf, pki->pem);
    return 0;
}

/* base64url (no padding) to bytes: their count, or -1. */
static inline int stub_b64url_decode(const char *in, uint8_t *out, size_t cap) {
    size_t n = strlen(in), o = 0;
    char *t = malloc(n + 4);
    if (!t) return -1;
    for (size_t i = 0; i < n; i++) t[i] = in[i] == '-' ? '+' : in[i] == '_' ? '/' : in[i];
    while (n % 4) t[n++] = '=';
    t[n] = '\0';
    int rc = mbedtls_base64_decode(out, cap, &o, (const unsigned char *)t, n) == 0 ? (int)o : -1;
    free(t);
    return rc;
}

/* The relay's key set: its one key, as JWK. */
static inline size_t stub_central_jwk(oc_issuer *k, char *out, size_t cap) {
    mbedtls_ecp_keypair *kp = mbedtls_pk_ec(k->key);
    uint8_t pt[65];
    size_t pl = 0;
    mbedtls_ecp_point_write_binary(&kp->MBEDTLS_PRIVATE(grp), &kp->MBEDTLS_PRIVATE(Q), MBEDTLS_ECP_PF_UNCOMPRESSED, &pl, pt, sizeof pt);
    char x[64], y[64], kid[OCD_JWT_THUMBPRINT_LEN + 1] = "";
    oc_b64url_encode(pt + 1, 32, x);
    oc_b64url_encode(pt + 33, 32, y);
    ocd_jwt_key_thumbprint(k->pem, strlen(k->pem) + 1, kid);
    int n = snprintf(out, cap, "{\"kty\":\"EC\",\"crv\":\"P-256\",\"alg\":\"ES256\",\"use\":\"sig\",\"kid\":\"%s\",\"x\":\"%s\",\"y\":\"%s\"}",
                     kid, x, y);
    return n > 0 ? (size_t)n : 0;
}

/* The keys it publishes now: the current one, the next, or both. */
static inline void stub_central_jwks(stub_central *c, char *out, size_t cap) {
    size_t o = (size_t)snprintf(out, cap, "{\"keys\":[");
    int any = 0;
    if (c->publish_old) { o += stub_central_jwk(&c->relay, out + o, cap - o); any = 1; }
    if (c->publish_next) { if (any) out[o++] = ','; o += stub_central_jwk(&c->next, out + o, cap - o); }
    snprintf(out + o, cap - o, "]}");
}

/* The relay's token for the person set, for `aud`, carrying `nonce`. */
static inline void stub_central_token(stub_central *c, const char *aud, const char *nonce, char *out, size_t cap) {
    char hdr[256], pl[2048], jti[40];
    static unsigned seq;
    snprintf(jti, sizeof jti, "jti-harness-%u", ++seq);
    oc_issuer_header(&c->relay, hdr, sizeof hdr);
    unsigned long long iat = c->now_ms / 1000u;
    snprintf(pl, sizeof pl,
             "{\"iss\":\"%s\",\"aud\":\"%s\",\"sub\":\"%s\",\"email\":\"%s\",\"email_verified\":true,\"name\":\"%s\","
             "\"idp\":\"%s\",\"nonce\":\"%s\",\"jti\":\"%s\",\"iat\":%llu,\"nbf\":%llu,\"exp\":%llu}",
             c->issuer, aud, c->sub, c->email, c->name, c->idp, nonce, jti, iat, iat, iat + 300);
    if (cap < 2048) { out[0] = '\0'; return; }
    oc_issuer *k = c->sign_next ? &c->next : &c->relay;
    oc_issuer_header(k, hdr, sizeof hdr);
    oc_issuer_mint(k, hdr, pl, out);
}

/* ---- the address proof: central asks the box -------------------------------- */

static inline int stub_central_prove(stub_central *c) {
    if (!c->daemon_port || !c->pk_b64[0]) return 0;
    uint8_t rnd[32];
    for (int i = 0; i < 32; i++) rnd[i] = (uint8_t)(i * 7 + 3);
    char nonce[64], body[160], resp[4096];
    oc_b64url_encode(rnd, sizeof rnd, nonce);
    nonce[43] = '\0';
    snprintf(body, sizeof body, "{\"nonce\":\"%s\"}", nonce);
    char origin[64];
    snprintf(origin, sizeof origin, "https://127.0.0.1:%d", c->daemon_port);
    int st = oc_test_web_call("127.0.0.1", c->daemon_port, c->daemon_fp, "POST", OCD_ADDRESS_PROOF_PATH, NULL,
                              "application/json", body, resp, sizeof resp);
    if (st != 200) return 0;
    const char *b = strstr(resp, "\r\n\r\n");
    char sig_b64[256];
    if (!b || !stub_json_str(b + 4, "signature", sig_b64, sizeof sig_b64)) return 0;
    /* The signature over openchime-address-proof-v1|<aud>|<nonce>, by the enrolled key. */
    uint8_t der[512], sig[256];
    size_t dl = 0, sl = 0;
    if (mbedtls_base64_decode(der, sizeof der, &dl, (const unsigned char *)c->pk_b64, strlen(c->pk_b64)) != 0 ||
        mbedtls_base64_decode(sig, sizeof sig, &sl, (const unsigned char *)sig_b64, strlen(sig_b64)) != 0) return 0;
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    char msg[512];
    int mn = snprintf(msg, sizeof msg, "%s|%s|%s", OCD_ADDRESS_PROOF_PREFIX, c->aud, nonce);
    uint8_t hash[32];
    int ok = mbedtls_pk_parse_public_key(&pk, der, dl) == 0 &&
             mbedtls_sha256((const unsigned char *)msg, (size_t)mn, hash, 0) == 0 &&
             mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, sizeof hash, sig, sl) == 0;
    mbedtls_pk_free(&pk);
    return ok;
}

/* ---- the handler -------------------------------------------------------------- */

static inline void stub_central_handle(void *ctx, const stub_req *rq, stub_resp *rs) {
    stub_central *c = ctx;
    int fail = stub_central_failing(c, rq->path);
    if (fail) { stub_resp_text(rs, fail, "application/json", "{\"error\":\"unavailable\"}"); return; }
    const char *J = "application/json";
    char v[2048];
    pthread_mutex_lock(&c->mu);
    if (stub_req_is(rq, "POST", OCW_CENTRAL_ENROLL_CHALLENGE)) {
        if (!c->reserved || !stub_json_str(rq->body, "audienceId", v, sizeof v) || strcmp(v, c->aud))
            stub_resp_text(rs, 404, J, "{\"error\":\"not reserved\"}");
        else stub_resp_text(rs, 200, J, "{\"nonce\":\"harness-nonce-%s\"}", c->aud);
    } else if (stub_req_is(rq, "POST", OCW_CENTRAL_ENROLL_CONFIRM)) {
        char sig_b64[256], nonce[256];
        int ok = c->reserved && stub_json_str(rq->body, "audienceId", v, sizeof v) && !strcmp(v, c->aud) &&
                 stub_json_str(rq->body, "nonce", nonce, sizeof nonce) && stub_json_str(rq->body, "signature", sig_b64, sizeof sig_b64);
        if (ok) {
            uint8_t der[512], sig[256];
            size_t dl = 0, sl = 0;
            char msg[512];
            int mn = snprintf(msg, sizeof msg, "openchime-enroll-v1|%s|%s", c->aud, nonce);
            uint8_t hash[32];
            mbedtls_pk_context pk;
            mbedtls_pk_init(&pk);
            ok = mbedtls_base64_decode(der, sizeof der, &dl, (const unsigned char *)c->pk_b64, strlen(c->pk_b64)) == 0 &&
                 mbedtls_base64_decode(sig, sizeof sig, &sl, (const unsigned char *)sig_b64, strlen(sig_b64)) == 0 &&
                 mbedtls_pk_parse_public_key(&pk, der, dl) == 0 &&
                 mbedtls_sha256((const unsigned char *)msg, (size_t)mn, hash, 0) == 0 &&
                 mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, sizeof hash, sig, sl) == 0;
            mbedtls_pk_free(&pk);
        }
        if (ok) c->confirmed = 1;
        stub_resp_text(rs, ok ? 200 : 403, J, ok ? "{\"active\":true}" : "{\"error\":\"proof\"}");
    } else if (stub_req_is(rq, "POST", OCW_CENTRAL_ENROLL_CLAIM)) {
        int ok = c->reserved;
        if (ok) c->claimed = 1;
        stub_resp_text(rs, ok ? 200 : 403, J, ok ? "{\"active\":true}" : "{\"error\":\"ticket\"}");
    } else if (stub_req_is(rq, "POST", OCW_CENTRAL_ADDRESS)) {
        pthread_mutex_unlock(&c->mu);
        int ok = stub_central_prove(c);
        pthread_mutex_lock(&c->mu);
        c->proof_ok = ok;
        if (ok) stub_resp_text(rs, 200, J, "{\"address\":\"127.0.0.1:%d\"}", c->daemon_port);
        else stub_resp_text(rs, 422, J, "{\"error\":\"the address did not prove\"}");
    } else if (stub_req_is(rq, "POST", OCW_CENTRAL_INVITE_NOTIFY)) {
        stub_resp_text(rs, 200, J, "{}");
    } else if (stub_req_is(rq, "POST", OCW_CENTRAL_PUSH_NOTIFY)) {
        stub_resp_text(rs, 200, J, "{\"staleTokens\":[%s]}", c->stale);
    } else if (stub_req_is(rq, "POST", OCW_CENTRAL_TLS_NAMES)) {
        if (c->names[0]) stub_resp_text(rs, 200, J, "{\"names\":\"%s\"}", c->names);
        else stub_resp_text(rs, 404, J, "{\"error\":\"no names\"}");
    } else if (stub_req_is(rq, "POST", OCW_CENTRAL_TLS_CERTIFICATE)) {
        uint8_t der[4096];
        char chain[9000], esc[12000];
        int dl = stub_json_str(rq->body, "csr", v, sizeof v) ? stub_b64url_decode(v, der, sizeof der) : -1;
        if (dl <= 0 || stub_issue_from_csr(&c->pki, der, (size_t)dl, c->names, chain, sizeof chain) != 0)
            stub_resp_text(rs, 400, J, "{\"error\":\"csr\"}");
        else {
            size_t o = 0;
            for (const char *p = chain; *p && o + 3 < sizeof esc; p++) {
                if (*p == '\n') { esc[o++] = '\\'; esc[o++] = 'n'; } else esc[o++] = *p;
            }
            esc[o] = '\0';
            stub_resp_text(rs, 200, J, "{\"chain_pem\":\"%s\"}", esc);
        }
    } else if (stub_req_is(rq, "POST", OCW_CENTRAL_INVITATIONS_TAKE)) {
        char out[6000];
        size_t o = (size_t)snprintf(out, sizeof out, "{\"invitations\":[");
        int first = 1;
        for (char *p = c->invites; *p; ) {
            char *nl = strchr(p, '\n'), *sp = strchr(p, ' ');
            if (!sp || (nl && sp > nl)) break;
            o += (size_t)snprintf(out + o, sizeof out - o, "%s{\"id\":\"%.*s\",\"address\":\"%.*s\"}", first ? "" : ",",
                                  (int)(sp - p), p, (int)((nl ? nl : p + strlen(p)) - sp - 1), sp + 1);
            first = 0;
            p = nl ? nl + 1 : p + strlen(p);
        }
        snprintf(out + o, sizeof out - o, "]}");
        c->invites[0] = '\0';
        stub_resp_text(rs, 200, J, "%s", out);
    } else if (stub_req_is(rq, "POST", OCW_CENTRAL_INVITATIONS_REPORT)) {
        stub_resp_text(rs, 200, J, "{}");
    } else if (!strncmp(rq->path, OCW_CENTRAL_RELEASE_BUILD, strlen(OCW_CENTRAL_RELEASE_BUILD))) {
        if (c->notes_status == 200) stub_resp_text(rs, 200, "text/markdown", "%s", c->notes_body);
        else stub_resp_text(rs, c->notes_status ? c->notes_status : 404, J, "{\"error\":\"no notes\"}");
    } else if (stub_req_is(rq, "GET", OCW_CENTRAL_OIDC "/jwks")) {
        char jwks[1024];
        stub_central_jwks(c, jwks, sizeof jwks);
        stub_resp_text(rs, 200, J, "%s", jwks);
    } else if (stub_req_is(rq, "GET", OCW_CENTRAL_OIDC "/authorize") || stub_req_is(rq, "POST", OCW_CENTRAL_OIDC "/authorize")) {
        /* The relay's page, as a person's browser meets it. With a person set,
         * single sign-on signs them straight in; without, the email-code form:
         * an address, then the code mailed to it. */
        char ws[256] = "", ru[1024] = "", nonce[256] = "", raw[1024];
        if (stub_req_query(rq, "workspace", raw, sizeof raw)) stub_pct_decode(raw, ws, sizeof ws);
        if (stub_req_query(rq, "redirect_uri", raw, sizeof raw)) stub_pct_decode(raw, ru, sizeof ru);
        if (stub_req_query(rq, "nonce", raw, sizeof raw)) stub_pct_decode(raw, nonce, sizeof nonce);
        int loop = !strncmp(ru, "http://127.0.0.1", 16) || !strncmp(ru, "http://localhost", 16) || !strncmp(ru, "http://[::1]", 12);
        char email[256] = "", code[32] = "";
        if (!strcmp(rq->method, "POST")) {
            const char *b = rq->body ? rq->body : "";
            const char *e = strstr(b, "email="), *k = strstr(b, "code=");
            if (e) { snprintf(raw, sizeof raw, "%.*s", (int)strcspn(e + 6, "&"), e + 6); stub_pct_decode(raw, email, sizeof email); }
            if (k) { snprintf(code, sizeof code, "%.*s", (int)strcspn(k + 5, "&"), k + 5); }
        }
        if (c->person_error[0] && loop) {
            stub_resp_header(rs, "Location: %s%cerror=%s", ru, strchr(ru, '?') ? '&' : '?', c->person_error);
            stub_resp_text(rs, 302, "text/html", "");
        } else if (!loop || strcmp(ws, c->aud) || !c->confirmed) {
            stub_resp_text(rs, 400, "text/html", "<p data-oc-page=\"relay\" data-oc-error=\"redirect\">refused</p>");
        } else if (c->sub[0] && !email[0] && !code[0]) {
            char tok[3000];
            stub_central_token(c, ws, nonce, tok, sizeof tok);
            stub_resp_header(rs, "Location: %s%ctoken=%s", ru, strchr(ru, '?') ? '&' : '?', tok);
            stub_resp_text(rs, 302, "text/html", "");
        } else if (email[0] && !code[0]) {
            snprintf(c->mailed_to, sizeof c->mailed_to, "%s", email);
            snprintf(c->mailed_code, sizeof c->mailed_code, "%06u", (unsigned)(c->now_ms / 1000u % 1000000u));
            stub_resp_text(rs, 200, "text/html", "<p data-oc-page=\"relay-code\">a code was mailed</p>");
        } else if (code[0]) {
            if (strcmp(code, c->mailed_code)) {
                stub_resp_text(rs, 200, "text/html", "<p data-oc-page=\"relay-code\" data-oc-error=\"code\">wrong code</p>");
            } else {
                snprintf(c->sub, sizeof c->sub, "email|%.*s", (int)(sizeof c->sub - 7), c->mailed_to);
                snprintf(c->email, sizeof c->email, "%s", c->mailed_to);
                if (!c->name[0]) snprintf(c->name, sizeof c->name, "%.*s", (int)(sizeof c->name - 1), c->mailed_to);
                snprintf(c->idp, sizeof c->idp, "email");
                char tok[3000];
                stub_central_token(c, ws, nonce, tok, sizeof tok);
                c->sub[0] = '\0';
                stub_resp_header(rs, "Location: %s%ctoken=%s", ru, strchr(ru, '?') ? '&' : '?', tok);
                stub_resp_text(rs, 302, "text/html", "");
            }
        } else {
            stub_resp_text(rs, 200, "text/html", "<p data-oc-page=\"relay-email\">your address</p>");
        }
    } else {
        stub_resp_text(rs, 404, J, "{\"error\":\"not found\"}");
    }
    pthread_mutex_unlock(&c->mu);
}

/* ---- the flow's handle ---------------------------------------------------------- */

static inline stub_central *stub_central_start(void) {
    stub_central *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    pthread_mutex_init(&c->mu, NULL);
    c->now_ms = UI_T0;
    if (oc_issuer_init(&c->relay, "central-relay-harness") != 0 || oc_issuer_init(&c->next, "central-relay-next-harness") != 0 ||
        testpki_init(&c->pki) != 0) { free(c); return NULL; }
    c->publish_old = 1;
    c->http = stub_http_start(stub_central_handle, c, NULL, NULL);
    if (!c->http) { oc_issuer_free(&c->relay); testpki_free(&c->pki); free(c); return NULL; }
    snprintf(c->url, sizeof c->url, "http://127.0.0.1:%d", stub_http_port(c->http));
    snprintf(c->issuer, sizeof c->issuer, "%s" OCW_CENTRAL_OIDC, c->url);
    return c;
}

static inline const char *stub_central_url(const stub_central *c) { return c->url; }

/* The time on what it signs from now on (the daemon's held wall clock). */
static inline void stub_central_now(stub_central *c, uint64_t wall_ms) {
    pthread_mutex_lock(&c->mu); c->now_ms = wall_ms; pthread_mutex_unlock(&c->mu);
}

/* The operator entered the box's enrollment code (oce1.<base64url JSON
 * {"aud","pk"}>) on central's page: the box is reserved. 0, or -1 for a code
 * that does not read. */
static inline int stub_central_reserve(stub_central *c, const char *code) {
    if (!code || strncmp(code, "oce1.", 5)) return -1;
    uint8_t js[2048];
    int n = stub_b64url_decode(code + 5, js, sizeof js - 1);
    if (n <= 0) return -1;
    js[n] = '\0';
    pthread_mutex_lock(&c->mu);
    int ok = stub_json_str((char *)js, "aud", c->aud, sizeof c->aud) && stub_json_str((char *)js, "pk", c->pk_b64, sizeof c->pk_b64);
    c->reserved = ok;
    pthread_mutex_unlock(&c->mu);
    return ok ? 0 : -1;
}

/* A managed box's binding, as central issues it: the one-time `ticket` it
 * claims with and its `audience`, reserved and active once claimed. */
static inline void stub_central_ticket(stub_central *c, const char *ticket, const char *audience) {
    pthread_mutex_lock(&c->mu);
    snprintf(c->aud, sizeof c->aud, "%s", audience);
    c->reserved = 1;
    c->confirmed = 1;
    (void)ticket;
    pthread_mutex_unlock(&c->mu);
}

/* Where the box answers its address proof: its port and certificate. */
static inline void stub_central_daemon(stub_central *c, int port, const uint8_t fp[32]) {
    pthread_mutex_lock(&c->mu);
    c->daemon_port = port;
    if (fp) memcpy(c->daemon_fp, fp, 32);
    pthread_mutex_unlock(&c->mu);
}

/* The person the next single sign-on signs in: their stable id, address and
 * name, and the provider ("google", "microsoft"). NULL `sub` clears it, so the
 * page asks for an address and mails a code instead. */
static inline void stub_central_person(stub_central *c, const char *sub, const char *email, const char *name, const char *idp) {
    pthread_mutex_lock(&c->mu);
    snprintf(c->sub, sizeof c->sub, "%s", sub ? sub : "");
    snprintf(c->email, sizeof c->email, "%s", email ? email : "");
    snprintf(c->name, sizeof c->name, "%s", name ? name : "");
    snprintf(c->idp, sizeof c->idp, "%s", idp ? idp : "google");
    pthread_mutex_unlock(&c->mu);
}

/* A demo invitation for `aud`, as central mints one (AUTH.md §8.12): the
 * relay's key, typ oc-demo-invite+jwt, iss the relay's issuer, role member,
 * fifteen minutes from the flow's time; `jti` names it. */
static inline void stub_central_demo_invite(stub_central *c, const char *aud, const char *jti, char *out, size_t cap) {
    char hdr[256], pl[1024], kid[OCD_JWT_THUMBPRINT_LEN + 1] = "";
    pthread_mutex_lock(&c->mu);
    ocd_jwt_key_thumbprint(c->relay.pem, strlen(c->relay.pem) + 1, kid);
    snprintf(hdr, sizeof hdr, "{\"alg\":\"ES256\",\"typ\":\"oc-demo-invite+jwt\",\"kid\":\"%s\"}", kid);
    unsigned long long iat = c->now_ms / 1000u;
    snprintf(pl, sizeof pl, "{\"iss\":\"%s\",\"aud\":\"%s\",\"jti\":\"%s\",\"role\":\"member\",\"iat\":%llu,\"exp\":%llu}",
             c->issuer, aud, jti, iat, iat + 900);
    if (cap >= 2048) oc_issuer_mint(&c->relay, hdr, pl, out);
    else if (cap) out[0] = '\0';
    pthread_mutex_unlock(&c->mu);
}

/* The audience the box enrolled with. */
static inline const char *stub_central_audience(stub_central *c) { return c->aud; }

/* A rotation's steps: which keys are published, and which the relay signs with. */
static inline void stub_central_keys(stub_central *c, int publish_old, int publish_next, int sign_next) {
    pthread_mutex_lock(&c->mu);
    c->publish_old = publish_old; c->publish_next = publish_next; c->sign_next = sign_next;
    pthread_mutex_unlock(&c->mu);
}

/* The current key, PEM: what a managed box pins (OPENCHIME_MANAGED_RELAY_KEY). */
static inline const char *stub_central_key_pem(stub_central *c) { return c->relay.pem; }

/* The relay's page sends the browser back with `error` (NULL: signs in again). */
static inline void stub_central_person_error(stub_central *c, const char *error) {
    pthread_mutex_lock(&c->mu);
    snprintf(c->person_error, sizeof c->person_error, "%s", error ? error : "");
    pthread_mutex_unlock(&c->mu);
}

/* The code the relay last mailed, and to whom. */
static inline void stub_central_mailed(stub_central *c, char *code, size_t ccap, char *to, size_t tcap) {
    pthread_mutex_lock(&c->mu);
    snprintf(code, ccap, "%s", c->mailed_code);
    if (to) snprintf(to, tcap, "%s", c->mailed_to);
    pthread_mutex_unlock(&c->mu);
}

static inline void stub_central_names(stub_central *c, const char *names) {
    pthread_mutex_lock(&c->mu); snprintf(c->names, sizeof c->names, "%s", names ? names : ""); pthread_mutex_unlock(&c->mu);
}

static inline void stub_central_notes(stub_central *c, int status, const char *body) {
    pthread_mutex_lock(&c->mu);
    c->notes_status = status;
    snprintf(c->notes_body, sizeof c->notes_body, "%s", body ? body : "");
    pthread_mutex_unlock(&c->mu);
}

/* An invitation queued for a managed box to make: its 32-character id and the address. */
static inline void stub_central_invite(stub_central *c, const char *id, const char *address) {
    pthread_mutex_lock(&c->mu);
    size_t o = strlen(c->invites);
    snprintf(c->invites + o, sizeof c->invites - o, "%s %s\n", id, address);
    pthread_mutex_unlock(&c->mu);
}

/* Push tokens central says no longer reach a phone, as a JSON list's insides ("\"t1\",\"t2\""). */
static inline void stub_central_stale(stub_central *c, const char *list) {
    pthread_mutex_lock(&c->mu); snprintf(c->stale, sizeof c->stale, "%s", list ? list : ""); pthread_mutex_unlock(&c->mu);
}

/* Every request whose path begins with `prefix` answered with `status` from
 * now on (0 lifts it). */
static inline void stub_central_fail(stub_central *c, const char *prefix, int status) {
    pthread_mutex_lock(&c->mu);
    int slot = -1;
    for (int i = 0; i < STUB_CENTRAL_FAILS; i++)
        if (!strcmp(c->fail[i].prefix, prefix)) slot = i;
    for (int i = 0; slot < 0 && i < STUB_CENTRAL_FAILS; i++)
        if (!c->fail[i].prefix[0]) slot = i;
    if (slot >= 0) {
        snprintf(c->fail[slot].prefix, sizeof c->fail[slot].prefix, "%s", status ? prefix : "");
        c->fail[slot].status = status;
    }
    pthread_mutex_unlock(&c->mu);
}

/* The box `d` enrolled as an operator does it: the code it printed at its
 * first start entered on central's page, and the box started again (with
 * `env`, NULL for the same) to find itself activated. 0 when the log says so. */
static inline int stub_central_enroll(stub_central *c, ui_daemon *d, const char *const *env) {
    char *log = ui_daemon_log(d);
    const char *k = log ? strstr(log, "enrollment page): ") : NULL;
    char code[2048] = "";
    if (k) snprintf(code, sizeof code, "%.*s", (int)strcspn(k + 18, "\r\n"), k + 18);
    free(log);
    if (!code[0] || stub_central_reserve(c, code) != 0) return -1;
    if (ui_daemon_restart(d, env) != 0) return -1;
    stub_central_daemon(c, ui_daemon_port(d), d->fp);
    return ui_daemon_logged(d, "enrollment activated") ? 0 : -1;
}

static inline int   stub_central_count(stub_central *c, const char *prefix) { return stub_http_count(c->http, prefix); }
static inline char *stub_central_last(stub_central *c, const char *prefix) { return stub_http_last_body(c->http, prefix); }

static inline void stub_central_stop(stub_central *c) {
    if (!c) return;
    stub_http_stop(c->http);
    oc_issuer_free(&c->relay);
    oc_issuer_free(&c->next);
    testpki_free(&c->pki);
    pthread_mutex_destroy(&c->mu);
    free(c);
}

#endif /* OC_NIGHTLY_STUBCENTRAL_H */
