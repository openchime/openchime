/* recognizer_parity: voice input's recognizer against its references
 * (libs/sttkit/tests/nightly/data/recognizer, made once and frozen): for every fixture the
 * same token ids, and the encoder's output and the first decoding step's logits
 * within 30 dB SNR of the reference's. It reads the committed
 * libs/sttkit/data/recognizer.bin, and fails, saying so, where that is missing. */
#include "check.h"
#include "testenv.h"
#include "stt/sttkit.h"
#include "stt/sttkit.model.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static double snr(const float *got, const float *want, size_t n) {
    double sig = 0, err = 0;
    for (size_t i = 0; i < n; i++) {
        double d = (double)got[i] - want[i];
        sig += (double)want[i] * want[i];
        err += d * d;
    }
    return err == 0 ? INFINITY : 10 * log10(sig / err);
}

static void *slurp_fx(const char *dir, const char *name, const char *ext, size_t *n) {
    char path[1200];
    snprintf(path, sizeof path, "%s/%s%s", dir, name, ext);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    void *p = malloc(len > 0 ? (size_t)len : 1);
    if (p && len > 0 && fread(p, 1, (size_t)len, f) != (size_t)len) { free(p); p = NULL; }
    fclose(f);
    *n = p ? (size_t)len : 0;
    return p;
}

/* The fixtures of libs/sttkit/tests/nightly/data/recognizer/manifest, every one or only the one
 * named `only`: the tokens, the encoder output and the first logits against
 * the references. Returns how many it checked, or -1 when the committed
 * recognizer.bin does not open. */
static int recognizer_walk(const char *only) {
    char data[1024], fixtures[1024], path[1200], err[512] = "";
    oc_test_tree_path("libs/sttkit/data/recognizer.bin", data, sizeof data);
    oc_test_tree_path("libs/sttkit/tests/nightly/data/recognizer", fixtures, sizeof fixtures);
    stt_recognizer *r = stt_recognizer_open(data, err, sizeof err);
    CHECK(r != NULL);   /* contract: the committed data loads */
    if (!r) { printf("    %s\n", err); return -1; }
    snprintf(path, sizeof path, "%s/manifest", fixtures);
    FILE *m = fopen(path, "r");
    CHECK(m != NULL);
    char line[8192];
    int count = 0;
    while (m && fgets(line, sizeof line, m)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        char name[64], ids[4096];
        size_t samples, ntok;
        int frames;
        if (sscanf(line, "%63s %zu %d %zu %4095s", name, &samples, &frames, &ntok, ids) != 5) { CHECK(0); break; }
        if (only && strcmp(name, only)) continue;
        int64_t want[300], got[300];
        size_t k = 0, n16 = 0, ne = 0, nl = 0, nids = 0;
        if (strcmp(ids, "-")) for (char *t = strtok(ids, ","); t && k < 300; t = strtok(NULL, ",")) want[k++] = atoll(t);
        int16_t *s16 = slurp_fx(fixtures, name, ".s16", &n16);
        float *eref = slurp_fx(fixtures, name, ".enc.f32", &ne), *lref = slurp_fx(fixtures, name, ".logits.f32", &nl);
        float *pcm = malloc((n16 / 2 + 1) * sizeof *pcm), *enc = NULL, *logits = malloc(32768 * sizeof *logits);
        for (size_t i = 0; s16 && i < n16 / 2; i++) pcm[i] = (float)s16[i] / 32768.0f;
        int fr = 0;
        int ok = s16 && eref && lref && n16 / 2 == samples && k == ntok &&
                 stt_rec_run(r, pcm, samples, got, stt_max_tokens(samples), &nids, &enc, &fr, logits, err, sizeof err) == 0;
        CHECK(ok);
        if (ok) {
            CHECK(fr == frames && ne == (size_t)frames * 320 * sizeof(float));   /* contract: the reference's frame count */
            CHECK(nids == ntok && (!nids || !memcmp(got, want, nids * sizeof *got)));   /* contract: the same tokens */
            double se = fr == frames && ne == (size_t)frames * 320 * sizeof(float) ? snr(enc, eref, (size_t)frames * 320) : 0;
            double sl = nl == 32768 * sizeof(float) ? snr(logits, lref, 32768) : 0;
            CHECK(se >= 30.0 && sl >= 30.0);   /* contract: within 30 dB of the reference */
            printf("  %-11s %3zu tokens, encoder %5.1f dB, logits %5.1f dB\n", name, nids, se, sl);
        }
        count++;
        free(s16); free(eref); free(lref); free(pcm); free(enc); free(logits);
    }
    if (m) fclose(m);
    stt_recognizer_close(r);
    return count;
}

/* Every fixture: made once to show the C engine matches the published model,
 * and run again after a change to it or to recognizer.bin (MANUAL:
 * OC_TEST_ONLY=recognizer_parity build/tests-nightly, TESTING.md §2.2). */
static void test_recognizer_parity_all(void) {
    CHECK(recognizer_walk(NULL) == 7);   /* contract: every fixture the manifest lists */
}

int run_recognizer_parity_tests(void) {
    printf("test_recognizer_parity: every fixture's tokens, encoder output and first logits against the frozen references\n");
    test_recognizer_parity_all();
    return failures;
}
