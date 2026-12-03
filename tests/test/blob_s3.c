/* Hermetic test for the S3 blob backend (ARCH-70, libs/openchimed/src/ocd/blob_backend.s3.c).
 *
 * A minimal fake S3 endpoint stands behind the backend's dialer, in process
 * (s3peer.h), and the real backend speaks plain HTTP to it, so the whole
 * put/get/delete vertical runs with **no network, no credentials, no external
 * service and no thread** -- the committed suite must never need any of those.
 *
 * What this can and cannot prove. It covers our side of the exchange: request
 * framing, the streaming body, response-header parsing (including body bytes
 * that arrive in the same read as the headers), size reporting, error statuses,
 * and that a well-formed SigV4 Authorization header is actually sent. It
 * CANNOT prove a real provider accepts our signatures — a fake validates
 * whatever we produce by construction. That gap is closed by the manual
 * tools/manual/s3_smoke.c run against a live provider.
 *
 * The fake keeps a connection open across requests, as S3 does, and counts the
 * connections the backend dials: that count is how the reuse of a kept
 * connection (and the cases that must not reuse one) is seen. */

#include "ocs/clock.h"
#include "ocd/blobstore.h"
#include "check.h"
#include "s3peer.h"
#include "testenv.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* --- the fake S3 endpoint -------------------------------------------------- */

#define FAKE_MAX_OBJ  (512 * 1024)

typedef struct {
    s3peer   peer;                    /* the connections, and how many were dialed */
    /* Behaviours a test asks for. */
    int      close_after;            /* close after each response, saying nothing */
    int      say_close;              /* answer `Connection: close`, but keep the connection */
    int      drop_second;            /* once: take a connection's second request, close unanswered */

    /* Exactly one object, which is all the backend ever handles per request. */
    char     key[256];
    uint8_t  body[FAKE_MAX_OBJ];
    size_t   body_len;
    int      have_obj;

    /* Observations the test asserts on. */
    char     last_method[16];
    char     last_uri[512];
    char     last_auth[512];
    char     last_sha_hdr[128];
    int      saw_request;
} fake_s3;

static fake_s3 g_fake;
static char    g_suite_dir[512];   /* the suite's own directory, made by its runner */

/* One request, answered (s3peer.h). */
static int fake_serve(void *ctx, s3peer_conn *c, const char *method, const char *target,
                      const char *head, const uint8_t *body, size_t blen) {
    fake_s3 *f = ctx;
    if (c->nth == 2 && f->drop_second) {          /* the stale-connection case */
        f->drop_second = 0;
        return S3PEER_DROP;
    }
    snprintf(f->last_method, sizeof f->last_method, "%s", method);
    snprintf(f->last_uri, sizeof f->last_uri, "%s", target);
    s3peer_header(head, "Authorization", f->last_auth, sizeof f->last_auth);
    s3peer_header(head, "x-amz-content-sha256", f->last_sha_hdr, sizeof f->last_sha_hdr);
    f->saw_request = 1;

    /* The object key is the path after /<bucket>/. */
    const char *k = f->last_uri;
    const char *slash = strchr(k + 1, '/');
    snprintf(f->key, sizeof f->key, "%.255s", slash ? slash + 1 : k);
    const char *conn_hdr = f->say_close ? "Connection: close\r\n" : "";

    if (strcmp(method, "PUT") == 0) {
        f->have_obj = blen <= sizeof f->body;
        f->body_len = f->have_obj ? blen : 0;
        if (f->have_obj) memcpy(f->body, body, blen);
        s3peer_respond(c, f->have_obj ? "200 OK" : "400 Bad Request", conn_hdr, NULL, 0);
    } else if (strcmp(method, "GET") == 0) {
        if (!f->have_obj) s3peer_respond(c, "404 Not Found", conn_hdr, NULL, 0);
        else s3peer_respond(c, "200 OK", conn_hdr, f->body, f->body_len);
    } else if (strcmp(method, "DELETE") == 0) {
        f->have_obj = 0;
        f->body_len = 0;
        s3peer_respond(c, "204 No Content", conn_hdr, NULL, 0);
    } else {
        s3peer_respond(c, "405 Method Not Allowed", conn_hdr, NULL, 0);
    }
    return f->close_after ? S3PEER_CLOSE : S3PEER_KEEP;
}

static int fake_accepts(fake_s3 *f) { return f->peer.dials; }

static void fake_set(fake_s3 *f, int *field, int v) { (void)f; *field = v; }

static void fake_start(fake_s3 *f) {
    memset(f, 0, sizeof *f);
    s3peer_install(&f->peer, fake_serve, f);
}

/* --- the test -------------------------------------------------------------- */

/* The store's configuration as the loader would hand it (config.h). */
static char g_ep[64];
static ocd_s3_config g_s3cfg;
static const ocd_s3_config *set_env_for(const fake_s3 *f) {
    (void)f;
    /* Explicit http:// keeps this plaintext, which is what the dialer carries:
     * a bare host would default to HTTPS, the right production default. */
    snprintf(g_ep, sizeof g_ep, "http://127.0.0.1:9000");
    g_s3cfg.endpoint = g_ep; g_s3cfg.bucket = "testbucket";
    g_s3cfg.access_key = "AKIDEXAMPLE"; g_s3cfg.secret_key = "SECRETEXAMPLEKEY"; g_s3cfg.region = "us-east-1";
    return &g_s3cfg;
}

static void test_clear_env(void) { memset(&g_s3cfg, 0, sizeof g_s3cfg); }

static void fill_pattern(uint8_t *b, size_t n, uint32_t seed) {
    uint32_t x = seed;
    for (size_t i = 0; i < n; i++) { x = x * 1664525u + 1013904223u; b[i] = (uint8_t)(x >> 24); }
}

/* A full streaming round-trip at `size`, written in `chunk`-sized pieces. */
static void round_trip(ocd_blobstore *bs, fake_s3 *f, const char *key,
                       size_t size, size_t chunk) {
    uint8_t *src = malloc(size), *got = malloc(size);
    CHECK(src && got);
    if (!src || !got) { free(src); free(got); return; }
    fill_pattern(src, size, (uint32_t)size);

    ocd_blob_writer *w = ocd_blob_put_begin(bs, key, size);
    CHECK(w != NULL);
    if (!w) { free(src); free(got); return; }
    for (size_t off = 0; off < size; off += chunk) {
        size_t n = (size - off < chunk) ? size - off : chunk;
        CHECK(ocd_blob_put_chunk(w, src + off, n) == 0);
    }
    CHECK(ocd_blob_put_commit(w) == 0);
    /* The fake reassembled exactly the bytes we streamed. */
    CHECK(f->body_len == size);
    CHECK(memcmp(f->body, src, size) == 0);

    uint64_t reported = 0;
    ocd_blob_reader *r = ocd_blob_get_begin(bs, key, &reported);
    CHECK(r != NULL);
    if (r) {
        CHECK(reported == (uint64_t)size);
        size_t total = 0;
        while (total < size) {
            long n = ocd_blob_get_chunk(r, got + total, size - total);
            if (n <= 0) break;
            total += (size_t)n;
        }
        ocd_blob_get_close(r);
        CHECK(total == size);
        CHECK(total == size && memcmp(src, got, size) == 0);
    }
    free(src); free(got);
}

/* A whole object fetched; 1 when it is `len` bytes equal to `want`. */
static int get_all(ocd_blobstore *bs, const char *key, const void *want, size_t len) {
    uint8_t got[256];
    uint64_t sz = 0;
    ocd_blob_reader *r = ocd_blob_get_begin(bs, key, &sz);
    if (!r) return 0;
    size_t total = 0;
    for (long n; total < sizeof got && (n = ocd_blob_get_chunk(r, got + total, sizeof got - total)) > 0; )
        total += (size_t)n;
    ocd_blob_get_close(r);
    return sz == len && total == len && memcmp(got, want, len) == 0;
}

static int put_all(ocd_blobstore *bs, const char *key, const void *data, size_t len) {
    ocd_blob_writer *w = ocd_blob_put_begin(bs, key, len);
    if (!w) return -1;
    if (ocd_blob_put_chunk(w, data, len) != 0) { ocd_blob_put_abort(w); return -1; }
    return ocd_blob_put_commit(w);
}

/* Connections are kept between requests (blob_backend.s3.c, "Connections are kept"):
 * successive requests share one; one the server closed while it was idle is
 * left for a new one without an error; one that fails before any byte of its
 * response is retried once on a new one; and a response that says
 * `Connection: close` is not kept. Each on a store of its own, so the counts
 * start from nothing kept. */
static void test_keepalive(void) {
    fake_s3 *f = &g_fake;
    /* Successive requests: one connection. */
    {
        ocd_blobstore *bs = ocd_blobstore_open_remote(&g_s3cfg);
        CHECK(bs != NULL);
        if (bs) {
            int a = fake_accepts(f);
            CHECK(put_all(bs, "kkkk0001", "kept", 4) == 0);
            CHECK(get_all(bs, "kkkk0001", "kept", 4));
            CHECK(ocd_blob_delete(bs, "kkkk0001") == 0);
            CHECK(fake_accepts(f) == a + 1);
            ocd_blobstore_close(bs);
        }
    }
    /* The server closes the kept connection while it is idle: the next request
     * goes on a new one, and succeeds. */
    {
        ocd_blobstore *bs = ocd_blobstore_open_remote(&g_s3cfg);
        CHECK(bs != NULL);
        if (bs) {
            fake_set(f, &f->close_after, 1);
            CHECK(put_all(bs, "kkkk0002", "idle", 4) == 0);
            fake_set(f, &f->close_after, 0);
            int a = fake_accepts(f);
            CHECK(get_all(bs, "kkkk0002", "idle", 4));
            CHECK(fake_accepts(f) == a + 1);
            ocd_blobstore_close(bs);
        }
    }
    /* A kept connection that takes the request and answers nothing (closed as
     * the request went out): retried once on a new one, and no error. */
    {
        ocd_blobstore *bs = ocd_blobstore_open_remote(&g_s3cfg);
        CHECK(bs != NULL);
        if (bs) {
            int a = fake_accepts(f);
            fake_set(f, &f->drop_second, 1);
            CHECK(put_all(bs, "kkkk0003", "late", 4) == 0);
            CHECK(get_all(bs, "kkkk0003", "late", 4));
            CHECK(fake_accepts(f) == a + 2);
            fake_set(f, &f->drop_second, 0);
            ocd_blobstore_close(bs);
        }
    }
    /* `Connection: close` is believed: the socket is left open by the server,
     * and still each request opens its own. */
    {
        ocd_blobstore *bs = ocd_blobstore_open_remote(&g_s3cfg);
        CHECK(bs != NULL);
        if (bs) {
            fake_set(f, &f->say_close, 1);
            int a = fake_accepts(f);
            CHECK(ocd_blob_delete(bs, "kkkk0002") == 0);
            CHECK(ocd_blob_delete(bs, "kkkk0003") == 0);
            CHECK(fake_accepts(f) == a + 2);
            fake_set(f, &f->say_close, 0);
            ocd_blobstore_close(bs);
        }
    }
}

/* An upload on a kept connection that goes stale before the store answers
 * (the server takes the request and closes it unanswered): the backend says
 * EAGAIN, since the body cannot be sent twice from there; the cache's
 * uploader, which has the blob, sends it once more on a new connection, and
 * does not count it as the store failing. */
/* One pass of the cache's uploader, on this thread: then `n` uploaded and
 * nothing pending. */
static int uploaded(ocd_blobstore *bs, uint64_t n, ocd_blob_cache_stats *st) {
    ocd_blobstore_cache_step(bs, ocs_clock_wall_ms());
    return ocd_blobstore_cache_stats(bs, st) == 0 && st->uploaded == n && st->pending_count == 0;
}
static void test_stale_put(void) {
    fake_s3 *f = &g_fake;
    const char *dir = g_suite_dir;
    {
        ocd_blobstore *bs = ocd_blobstore_open_remote(&g_s3cfg);
        CHECK(bs != NULL);
        if (bs) {
            int a = fake_accepts(f);
            CHECK(put_all(bs, "kkkk0010", "kept", 4) == 0);
            fake_set(f, &f->drop_second, 1);
            errno = 0;
            CHECK(put_all(bs, "kkkk0011", "late", 4) == -1 && errno == EAGAIN);
            CHECK(put_all(bs, "kkkk0011", "late", 4) == 0);      /* a new connection */
            CHECK(get_all(bs, "kkkk0011", "late", 4));
            CHECK(fake_accepts(f) == a + 2);
            fake_set(f, &f->drop_second, 0);
            ocd_blobstore_close(bs);
        }
    }
    /* Two kept connections idle; one goes stale under a PUT: the other is
     * dropped with it, so the retry reaches the store on a new connection
     * rather than on another socket kept as long. */
    {
        ocd_blobstore *bs = ocd_blobstore_open_remote(&g_s3cfg);
        CHECK(bs != NULL);
        if (bs) {
            ocd_blob_writer *w1 = ocd_blob_put_begin(bs, "abcd0020", 2);
            ocd_blob_writer *w2 = ocd_blob_put_begin(bs, "abcd0021", 2);
            CHECK(w1 && w2);
            CHECK(w1 && ocd_blob_put_chunk(w1, "w1", 2) == 0 && ocd_blob_put_commit(w1) == 0);
            CHECK(w2 && ocd_blob_put_chunk(w2, "w2", 2) == 0 && ocd_blob_put_commit(w2) == 0);
            fake_set(f, &f->drop_second, 1);
            errno = 0;
            CHECK(put_all(bs, "abcd0022", "late", 4) == -1 && errno == EAGAIN);
            int a = fake_accepts(f);
            CHECK(put_all(bs, "abcd0022", "late", 4) == 0);
            CHECK(fake_accepts(f) == a + 1);                       /* a new connection */
            fake_set(f, &f->drop_second, 0);
            ocd_blobstore_close(bs);
        }
    }
    {
        char cdir[700];
        oc_test_path(cdir, sizeof cdir, dir, "stale-cache");
        mkdir(cdir, 0700);
        ocd_blobstore *bs = ocd_blobstore_open_stepped(cdir, &g_s3cfg);
        CHECK(bs != NULL);
        if (bs) {
            ocd_blob_cache_policy p;
            memset(&p, 0, sizeof p);
            p.retry_base_ms = 10000; p.retry_cap_ms = 10000;   /* a backoff would show */
            ocd_blobstore_cache_policy(bs, &p);
            ocd_blob_cache_stats st;
            CHECK(put_all(bs, "abcd0012", "first", 5) == 0);
            CHECK(uploaded(bs, 1, &st));
            fake_set(f, &f->drop_second, 1);
            CHECK(put_all(bs, "abcd0013", "second", 6) == 0);
            CHECK(uploaded(bs, 2, &st));
            CHECK(st.failures == 0 && st.next_try_ms == 0 && st.last_error[0] == '\0');
            fake_set(f, &f->drop_second, 0);
            ocd_blobstore_close(bs);
        }
    }
    /* Short of disk the cache streams an upload straight to the store, with
     * nothing kept to send again: on a new connection each time, so a kept
     * one gone stale is never under it. The second upload would be the kept
     * connection's second request, the one the fake drops. */
    {
        char cdir[700];
        oc_test_path(cdir, sizeof cdir, dir, "direct-cache");
        mkdir(cdir, 0700);
        ocd_blobstore *bs = ocd_blobstore_open_stepped(cdir, &g_s3cfg);
        CHECK(bs != NULL);
        if (bs) {
            ocd_blob_cache_policy p;
            memset(&p, 0, sizeof p);
            p.floor_bytes = UINT64_MAX / 4;   /* no room: every upload goes direct */
            ocd_blobstore_cache_policy(bs, &p);
            int a = fake_accepts(f);
            CHECK(put_all(bs, "abcd0030", "first", 5) == 0);
            fake_set(f, &f->drop_second, 1);
            CHECK(put_all(bs, "abcd0031", "second", 6) == 0);
            CHECK(fake_accepts(f) == a + 2);
            CHECK(get_all(bs, "abcd0031", "second", 6));
            fake_set(f, &f->drop_second, 0);
            ocd_blobstore_close(bs);
        }
    }
}

/* The backend itself, uncached: every call is a request the fake sees. The
 * cache in front of it has its own suite (tests/test/blob_cache.c). */
static void test_round_trip(void) {
    fake_s3 *f = &g_fake;
    ocd_blobstore *bs = ocd_blobstore_open_remote(&g_s3cfg);
    CHECK(bs != NULL);
    CHECK(!ocd_blobstore_is_local(bs));
    if (!bs) return;

    /* Single-chunk, multi-chunk, and a chunk size that leaves a partial final
     * write — the last is what catches off-by-one errors in the body loop. */
    round_trip(bs, f, "aaaa0001", 11, 64 * 1024);
    round_trip(bs, f, "aaaa0002", 200 * 1024, 64 * 1024);
    round_trip(bs, f, "aaaa0003", 100000, 7777);

    /* The request the backend actually sent: path-style URI, SigV4 header with
     * the right algorithm + credential scope, and the unsigned-payload marker
     * that lets the body stream. */
    CHECK(f->saw_request == 1);
    CHECK(strncmp(f->last_uri, "/testbucket/", 12) == 0);
    CHECK(strncmp(f->last_auth, "AWS4-HMAC-SHA256 ", 17) == 0);
    CHECK(strstr(f->last_auth, "Credential=AKIDEXAMPLE/") != NULL);
    CHECK(strstr(f->last_auth, "/us-east-1/s3/aws4_request") != NULL);
    CHECK(strstr(f->last_auth, "SignedHeaders=") != NULL);
    CHECK(strstr(f->last_auth, "Signature=") != NULL);
    CHECK(strcmp(f->last_sha_hdr, "UNSIGNED-PAYLOAD") == 0);

    /* With a prefix, the keys go under it, and still round-trip. */
    {
        g_s3cfg.prefix = "p/q/2";
        ocd_blobstore *pb = ocd_blobstore_open_remote(&g_s3cfg);
        CHECK(pb != NULL);
        if (pb) {
            round_trip(pb, f, "cccc0001", 1000, 4096);
            CHECK(strncmp(f->last_uri, "/testbucket/p/q/2/cccc0001", 26) == 0);
            ocd_blobstore_close(pb);
        }
        g_s3cfg.prefix = NULL;
    }

    /* Delete, then confirm the object is really gone (the fake 404s), and
     * that the caller can tell gone from unreachable. */
    CHECK(ocd_blob_delete(bs, "aaaa0003") == 0);
    errno = 0;
    ocd_blob_reader *gone = ocd_blob_get_begin(bs, "aaaa0003", NULL);
    CHECK(gone == NULL);
    CHECK(errno == ENOENT);
    if (gone) ocd_blob_get_close(gone);
    /* Deleting an absent key is documented as success, not an error. */
    CHECK(ocd_blob_delete(bs, "aaaa0009") == 0);

    ocd_blobstore_close(bs);
}

/* The backend is chosen by configuration (ARCH-70). */
static void test_backend_choice(void) {
    char fsdir[700];
    oc_test_path(fsdir, sizeof fsdir, g_suite_dir, "fs");
    test_clear_env();
    /* No S3 credentials -> the local-filesystem backend, which works against a
     * real directory rather than the fake endpoint. */
    ocd_blobstore *local = ocd_blobstore_open(fsdir, NULL);
    CHECK(ocd_blobstore_is_local(local));
    CHECK(local != NULL);
    if (local) {
        ocd_blob_writer *w = ocd_blob_put_begin(local, "bbbb0001", 4);
        CHECK(w != NULL);
        if (w) {
            CHECK(ocd_blob_put_chunk(w, "abcd", 4) == 0);
            CHECK(ocd_blob_put_commit(w) == 0);
        }
        uint8_t got[8];
        ocd_blob_reader *r = ocd_blob_get_begin(local, "bbbb0001", NULL);
        CHECK(r != NULL);
        if (r) {
            CHECK(ocd_blob_get_chunk(r, got, sizeof got) == 4);
            CHECK(memcmp(got, "abcd", 4) == 0);
            ocd_blob_get_close(r);
        }
        ocd_blob_delete(local, "bbbb0001");
        ocd_blobstore_close(local);
    }

    /* A partial S3 configuration is refused by the loader (config.c),
     * never reaching the store; a backend configuration with no keys does not
     * open either, rather than falling back to local disk. */
    { ocd_s3_config part = { "http://127.0.0.1:1", "testbucket", NULL, NULL, NULL, NULL };
      CHECK(ocd_blobstore_open(fsdir, &part) == NULL); }
    test_clear_env();
}

int run_blob_s3_tests(void) {
    printf("test_blob_s3: fake S3 endpoint: streaming put/get round-trip, "
           "sizes, SigV4 header shape, delete, 404, config selection, kept connections\n");
    fake_s3 *f = &g_fake;
    fake_start(f);
    /* The suite's own directory: the S3 backend ignores it, the local one
     * stores under it. */
    CHECK(oc_test_mkdtemp("blob-s3", g_suite_dir, sizeof g_suite_dir) == 0);
    set_env_for(f);
    test_stale_put();
    test_round_trip();
    test_keepalive();
    test_backend_choice();
    s3peer_remove();
    oc_test_rmtree(g_suite_dir);
    return failures;
}
