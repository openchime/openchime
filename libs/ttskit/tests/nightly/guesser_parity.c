/* guesser_parity: ttskit's C guesser against Phonetisaurus's own decoder on
 * every word of the reference (libs/ttskit/tests/nightly/data/ttskit_guess_ref.txt). */
#include "check.h"
#include "testenv.h"
#include "tts/ttskit.h"
#include "tts/ttskit.priv.h"

#include <stdio.h>
#include <string.h>

/* The tree's data, found from the binary (testenv.h). */
static char g_data[1024];
static const char *data_file(const char *name, char *out, size_t cap) {
    snprintf(out, cap, "%s/%s", g_data, name);
    return out;
}

/* libs/ttskit/tests/nightly/data/ttskit_guess_ref.txt is Phonetisaurus's decoder (phonetisaurus-g2pfst,
 * best path) on 3,010 words with the model guesses.bin was packed from. Returns
 * how many of its first `limit` words (all of them when 0) the C decoder
 * pronounces identically. */
static int guess_agreement(int limit, int *total) {
    tts_guesser g;
    char err[256];
    *total = 0;
    char gp[1100], ref[1024];
    if (tts_guesser_open(data_file("guesses.bin", gp, sizeof gp), NULL, &g, err, sizeof err) != 0) { printf("    %s\n", err); return 0; }
    FILE *f = fopen(oc_test_tree_path("libs/ttskit/tests/nightly/data/ttskit_guess_ref.txt", ref, sizeof ref), "r");
    if (!f) { tts_guesser_close(&g); return 0; }
    char line[512], out[256];
    int same = 0;
    while ((limit == 0 || *total < limit) && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = '\0';
        (*total)++;
        tts_guess(&g, line, out, sizeof out);
        if (strcmp(out, tab + 1) == 0) same++;
    }
    fclose(f);
    tts_guesser_close(&g);
    return same;
}

/* The whole agreement check, made once to show the C decoder matches
 * Phonetisaurus, and run again after a change to the guesser or guesses.bin
 * (MANUAL: OC_TEST_ONLY=guesser_parity build/tests-nightly, TESTING.md §2.2). One word
 * in the reference ("doman") has two paths within rounding of each other;
 * allow one in 1,000. */
static void test_guesser_parity(void) {
    oc_test_tree_path("libs/ttskit/data/en-US", g_data, sizeof g_data);
    int total, same = guess_agreement(0, &total);
    CHECK(total == 3010);
    CHECK(total > 0 && same * 1000 >= total * 999);
    if (same != total) printf("    guesser agrees on %d of %d words\n", same, total);
}

int run_guesser_parity_tests(void) {
    printf("guesser_parity: the C guesser against Phonetisaurus on all 3,010 reference words\n");
    test_guesser_parity();
    return failures;
}
