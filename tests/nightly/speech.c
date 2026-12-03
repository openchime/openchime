/* The speech round trip: the built daemon says a sentence with read-aloud's
 * voice model and its data beside it (--tts-say), then hears its own recording
 * with voice input's recognizer (--stt-hear). Judged on words, with a
 * tolerance -- at least two thirds of the words said must be heard -- not on
 * the exact string, since a recognizer may render "speaks." as "speaks". */
#include "check.h"
#include "testenv.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* Lowercase words of letters and digits, at most `max`, into `w`. */
static int words(const char *s, char w[][32], int max) {
    int n = 0, len = 0;
    for (const char *p = s;; p++) {
        int c = (unsigned char)*p;
        if (c && isalnum(c)) {
            if (len < 31 && n < max) w[n][len++] = (char)tolower(c);
            continue;
        }
        if (len && n < max) { w[n][len] = 0; n++; }
        len = 0;
        if (!c) break;
    }
    return n;
}

/* `argv` run to its end; its standard output into `out`. 0 when it exited 0. */
static int run_capture(char *const argv[], char *out, size_t cap) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]); close(fds[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(fds[1]);
    size_t got = 0;
    ssize_t r;
    while (out && got + 1 < cap && (r = read(fds[0], out + got, cap - 1 - got)) > 0) got += (size_t)r;
    if (out) out[got] = 0;
    close(fds[0]);
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

static void test_speech(void) {
    char bin[1024], dir[256], wav[300], heard[4096] = "";
    static const char said[] = "This build speaks.";
    if (!oc_test_tree_path("build/openchimed", bin, sizeof bin) || access(bin, X_OK) != 0) {
        printf("  FAIL speech: no build/openchimed (make build builds it)\n");
        { failures++; return; }
    }
    CHECK(oc_test_mkdtemp("speech", dir, sizeof dir) == 0);
    snprintf(wav, sizeof wav, "%s/said.wav", dir);
    char *say[] = { bin, "--tts-say", "expr-voice-2-f", (char *)said, wav, NULL };
    char *hear[] = { bin, "--stt-hear", wav, NULL };
    CHECK(run_capture(say, NULL, 0) == 0);
    CHECK(run_capture(hear, heard, sizeof heard) == 0);
    char want[16][32], got[64][32];
    int nw = words(said, want, 16), ng = words(heard, got, 64), hits = 0;
    for (int i = 0; i < nw; i++)
        for (int j = 0; j < ng; j++)
            if (!strcmp(want[i], got[j])) { hits++; break; }
    printf("  heard: %s (%d of %d words)\n", heard, hits, nw);
    CHECK(nw > 0 && hits * 3 >= nw * 2);
    oc_test_rmtree(dir);
}

int run_speech_tests(void) {
    printf("speech: the daemon says a sentence and hears its own recording\n");
    test_speech();
    return failures;
}
