/* The relay's published keys -- see relaykeys.h. */

#include "ocs/clock.h"
#include "ocd/relaykeys.h"
#include "ocd/harness.h"
#include "ocd/https_client.h"
#include "oct/json.h"
#include "ocd/jwt.h"

#include <mbedtls/pk.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define REFRESH_MS (24ull * 60 * 60 * 1000)   /* daily */
#define RETRY_MS   (60ull * 1000)             /* until the relay first answers, and after a failure */
#define TIMEOUT_MS 10000

struct ocd_relaykeys {
    pthread_t       th;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int             stop, fetched;
    int             threaded;   /* started with its thread, which stop joins */
    uint64_t        due_ms;     /* wall clock: the next fetch */
    char            url[512];
    ocd_dbwriter    *dbw;
};

static uint64_t now_ms(void) { return ocs_clock_wall_ms(); }

int ocd_relaykeys_pem(const char *jwks, size_t len, char *out, size_t cap) {
    static const unsigned char SPKI[] = { 0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02,
                                          0x01, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03,
                                          0x42, 0x00, 0x04 };
    if (!jwks || !out || cap == 0) return -1;
    out[0] = '\0';
    oct_json d;
    if (oct_json_parse(&d, jwks, len) != 0) return -1;
    int keys = oct_json_get(&d, 0, "keys");
    if (keys < 0 || d.t[keys].type != JSMN_ARRAY) { oct_json_free(&d); return -1; }
    int n = 0, rc = 0;
    size_t used = 0;
    for (int k = 0, i = keys + 1; k < d.t[keys].size && i < d.n && n < OCD_RELAYKEYS_MAX; k++, i = oct_json_skip(&d, i)) {
        char kty[8], crv[16], use[8], alg[16], x[64], y[64];
        if (d.t[i].type != JSMN_OBJECT || oct_json_get_str(&d, i, "kty", kty, sizeof kty) != 0 || strcmp(kty, "EC") != 0 ||
            oct_json_get_str(&d, i, "crv", crv, sizeof crv) != 0 || strcmp(crv, "P-256") != 0) continue;
        /* a key marked for anything but signing, or for another algorithm, is not the relay's token key */
        if (oct_json_get_str(&d, i, "use", use, sizeof use) == 0 && strcmp(use, "sig") != 0) continue;
        if (oct_json_get_str(&d, i, "alg", alg, sizeof alg) == 0 && strcmp(alg, "ES256") != 0) continue;
        unsigned char der[sizeof SPKI + 64];
        memcpy(der, SPKI, sizeof SPKI);
        if (oct_json_get_str(&d, i, "x", x, sizeof x) != 0 || oct_json_get_str(&d, i, "y", y, sizeof y) != 0 ||
            ocd_base64url_decode(x, strlen(x), der + sizeof SPKI, 32) != 32 ||
            ocd_base64url_decode(y, strlen(y), der + sizeof SPKI + 32, 32) != 32) continue;
        /* parsed, so a point that is not on the curve goes no further */
        mbedtls_pk_context pk;
        mbedtls_pk_init(&pk);
        if (mbedtls_pk_parse_public_key(&pk, der, sizeof der) == 0) {
            if (mbedtls_pk_write_pubkey_pem(&pk, (unsigned char *)out + used, cap - used) == 0) {
                used += strlen(out + used);
                n++;
            } else {
                rc = -1;   /* it does not fit */
            }
        }
        mbedtls_pk_free(&pk);
        if (rc) break;
    }
    oct_json_free(&d);
    if (rc) { out[0] = '\0'; return -1; }
    return n;
}

/* One fetch. 0 if the writer was given a key set. */
static int fetch(ocd_relaykeys *rk) {
    ocd_https_resp r;
    char err[200];
    if (ocd_https_request("GET", rk->url, NULL, NULL, 0, "Accept: application/json\r\n", TIMEOUT_MS, &r,
                         err, sizeof err) != 0) {
        fprintf(stderr, "openchimed: the relay's keys at %s: %s\n", rk->url, err);
        return -1;
    }
    int rc = -1;
    char *pem = malloc(OCD_RELAYKEYS_MAX * 256);
    if (pem && r.status == 200 && r.body) {
        int n = ocd_relaykeys_pem(r.body, r.body_len, pem, OCD_RELAYKEYS_MAX * 256);
        if (n > 0) {
            ocd_dbwriter_set_relay_keys(rk->dbw, pem);
            rc = 0;
        } else {
            fprintf(stderr, "openchimed: the relay's keys at %s: no ES256 key in the answer\n", rk->url);
        }
    } else if (pem) {
        fprintf(stderr, "openchimed: the relay's keys at %s: HTTP %d\n", rk->url, r.status);
    }
    free(pem);
    ocd_https_resp_free(&r);
    return rc;
}

uint64_t ocd_relaykeys_step(ocd_relaykeys *rk, uint64_t now) {
    if (!rk) return UINT64_MAX;
    pthread_mutex_lock(&rk->mu);
    uint64_t due = rk->due_ms;
    int go = !rk->stop && due <= now;
    pthread_mutex_unlock(&rk->mu);
    if (!go) return due;
    int ok = fetch(rk) == 0;
    pthread_mutex_lock(&rk->mu);
    if (ok) rk->fetched = 1;
    rk->due_ms = due = now + (ok ? REFRESH_MS : RETRY_MS);
    pthread_mutex_unlock(&rk->mu);
    return due;
}

/* The thread: a step, then a sleep until the next fetch is due. */
static void *worker(void *arg) {
    ocd_relaykeys *rk = arg;
    int first = 1;
    for (;;) {
        uint64_t due = ocd_relaykeys_step(rk, now_ms());
        if (first) { first = 0; OCD_HARNESS_WORK_END(); }   /* the start's step is done (harness.h) */
        pthread_mutex_lock(&rk->mu);
        uint64_t now = now_ms();
        if (!rk->stop && due > now) {
            uint64_t due_mono = ocs_clock_mono_ms() + (due - now);
            while (!rk->stop && now_ms() < due)
                if (ocs_clock_wait_until(&rk->cv, &rk->mu, CLOCK_REALTIME, due_mono) != 0) break;
        }
        int stop = rk->stop;
        pthread_mutex_unlock(&rk->mu);
        if (stop) break;
    }
    return NULL;
}

ocd_relaykeys *ocd_relaykeys_new(const char *jwks_url, ocd_dbwriter *dbw) {
    if (!jwks_url || !dbw || strlen(jwks_url) >= sizeof ((ocd_relaykeys *)0)->url) return NULL;
    ocd_relaykeys *rk = calloc(1, sizeof *rk);
    if (!rk) return NULL;
    snprintf(rk->url, sizeof rk->url, "%s", jwks_url);
    rk->dbw = dbw;
    rk->due_ms = now_ms();                 /* the first fetch at once */
    pthread_mutex_init(&rk->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_REALTIME);
    pthread_cond_init(&rk->cv, &ca);
    pthread_condattr_destroy(&ca);
    return rk;
}

ocd_relaykeys *ocd_relaykeys_start(const char *jwks_url, ocd_dbwriter *dbw) {
    ocd_relaykeys *rk = ocd_relaykeys_new(jwks_url, dbw);
    if (!rk) return NULL;
    OCD_HARNESS_WORK_BEGIN();                /* until its first step is done (harness.h) */
    if (pthread_create(&rk->th, NULL, worker, rk) != 0) {
        OCD_HARNESS_WORK_END();
        ocd_relaykeys_stop(rk);
        return NULL;
    }
    rk->threaded = 1;
    return rk;
}

int ocd_relaykeys_fetched(ocd_relaykeys *rk) {
    if (!rk) return 0;
    pthread_mutex_lock(&rk->mu);
    int f = rk->fetched;
    pthread_mutex_unlock(&rk->mu);
    return f;
}

void ocd_relaykeys_stop(ocd_relaykeys *rk) {
    if (!rk) return;
    pthread_mutex_lock(&rk->mu);
    rk->stop = 1;
    pthread_cond_signal(&rk->cv);
    pthread_mutex_unlock(&rk->mu);
    if (rk->threaded) pthread_join(rk->th, NULL);
    pthread_mutex_destroy(&rk->mu);
    pthread_cond_destroy(&rk->cv);
    free(rk);
}
