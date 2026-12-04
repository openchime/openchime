/* The daemon's summary core (sum_core.c) over sumkit: every grammar its prompt
 * builders write parses in sumkit's grammar subset, and answers chosen under a
 * grammar from random logits over the real vocabulary stay inside it and read
 * back as notes. */
#include "check.h"
#include "ocd/sum_core.h"
#include "sk/sumkit.file.h"
#include "sk/sumkit.h"
#include "testenv.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int file_has(const char *msg, const char *want) {
    int ok = strstr(msg, want) != NULL;
    if (!ok) printf("    message \"%s\" lacks \"%s\"\n", msg, want);
    return ok;
}

/* The grammars libs/openchimed/src/ocd/sum_core.c writes, over lines of each size it meets. */
static int builder_grammar_checks(void) {
    int ok = 1;
    char err[256];
    ocd_sum_lines l = { 0 };
    for (int i = 0; i < 40; i++) {
        int64_t id = i + 1;
        ocd_sum_lines_add(&l, "Rosa: the invoice is 10,000 and it is late", i % 3 == 1, NULL, &id, 1);
        if (i == 0 || i == 4 || i == 39) {
            ocd_sum_buf pr = { 0 }, gr = { 0 };
            ok &= ocd_sum_notes_prompt("Messages from #x.", &l, ocd_sum_notes_for(ocd_sum_lines_tokens(&l), l.n), &pr, &gr) == 0;
            sk_grammar *g = sk_grammar_new(gr.p, err, sizeof err);
            if (!g) printf("    notes grammar: %s\n", err);
            ok &= g != NULL;
            sk_grammar_free(g);
            ocd_sum_buf_free(&pr); ocd_sum_buf_free(&gr);
            size_t sizes[] = { 12, 300, 4000, 20000 };
            for (size_t k = 0; k < 4; k++) {
                ocd_sum_caps c;
                ocd_sum_caps_for(sizes[k], &c);
                ok &= ocd_sum_final_prompt("Messages from #x.", &l, &c, &pr, &gr) == 0;
                g = sk_grammar_new(gr.p, err, sizeof err);
                if (!g) printf("    summary grammar: %s\n", err);
                ok &= g != NULL;
                sk_grammar_free(g);
                ocd_sum_buf_free(&pr); ocd_sum_buf_free(&gr);
            }
        }
    }
    ocd_sum_buf pr = { 0 }, gr = { 0 };
    ok &= ocd_sum_rewrite_prompt("[3] The release moved to Friday because the review found a bug.", 8, &pr, &gr) == 0;
    sk_grammar *g = gr.p ? sk_grammar_new(gr.p, err, sizeof err) : NULL;
    ok &= gr.p == NULL || g != NULL;
    sk_grammar_free(g);
    ocd_sum_buf_free(&pr); ocd_sum_buf_free(&gr);
    ocd_sum_lines_free(&l);
    /* What the subset does not have, each refused with the reason. */
    static const struct { const char *g, *want; } bad[] = {
        { "root ::= x\n", "a rule used but not defined" },
        { "root ::= [a-z\n", "does not end" },
        { "root ::= \"a\" !\n", "do not have" },
        { "start ::= \"a\"\n", "no root rule" },
        { "root ::= \"a\"\nroot ::= \"b\"\n", "defined twice" },
        { "root ::= \"\\q\"\n", "escape" },
        { "root ::= \"a\"{3,1}\n", "counts are wrong" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        sk_grammar *b = sk_grammar_new(bad[i].g, err, sizeof err);
        ok &= !b && file_has(err, "does not parse") && file_has(err, bad[i].want);
        sk_grammar_free(b);
    }
    return ok;
}

static void test_builder_grammar(void) { CHECK(builder_grammar_checks()); }

/* Answers chosen under a grammar, from random logits over the real
 * vocabulary: every token taken is one the grammar allows, the answer ends only
 * where it can, and what is written reads back as notes. */
static int forced_answer_checks(void) {
    char root[1024], path[1200], err[256];
    oc_test_tree_path("tests/test/data/summary", root, sizeof root);
    snprintf(path, sizeof path, "%s/tokenizer.bin", root);
    sk_file *f = sk_open_tokenizer(path, err, sizeof err);
    sk_tokenizer *t = f ? sk_tokenizer_new(f, err, sizeof err) : NULL;
    if (!t) { printf("    %s\n", err); sk_close(f); return 0; }
    const sk_config *c = sk_config_of(f);
    sk_sampler *s = sk_sampler_new(t, c, 0.8f, 1.75f, 2, ":\"*");
    ocd_sum_lines l = { 0 };
    for (int i = 0; i < 6; i++) {
        int64_t id = i + 1;
        ocd_sum_lines_add(&l, "Dev: the backup took 3 hours", 0, NULL, &id, 1);
    }
    ocd_sum_buf pr = { 0 }, gr = { 0 };
    ocd_sum_notes_prompt("Messages from #ops.", &l, 3, &pr, &gr);
    sk_grammar *g = sk_grammar_new(gr.p, err, sizeof err);
    float *lg = malloc((size_t)c->n_vocab * sizeof *lg);
    int ok = s && g && lg, ended = 0;
    uint32_t seed = 12345;
    char text[8192];
    size_t tn = 0;
    for (int run = 0; run < 3 && ok; run++) {
        sk_grammar_reset(g);
        sk_sampler_reset(s);
        tn = 0;
        for (int step = 0; step < 400 && ok; step++) {
            for (uint32_t i = 0; i < c->n_vocab; i++) {
                seed = seed * 1664525u + 1013904223u;
                lg[i] = (float)(seed >> 8) / 16777216.0f * 10.0f;
            }
            /* now and then the end token is the model's favourite */
            if (step > 20 && step % 7 == 0) lg[c->eog[0]] = 100.0f;
            int32_t tok = sk_sampler_pick(s, lg, g);
            if (tok < 0) { ok = 0; break; }
            int eog = 0;
            for (uint32_t e = 0; e < c->n_eog; e++) eog |= (int32_t)c->eog[e] == tok;
            if (eog) { ok &= sk_grammar_accepting(g); ended++; break; }
            size_t len;
            const char *b = sk_token_bytes(t, tok, &len);
            ok &= sk_grammar_accept(g, b, len) == 0 && tn + len < sizeof text;
            if (ok) { memcpy(text + tn, b, len); tn += len; }
            sk_sampler_accept(s, tok);
        }
        text[tn] = 0;
        /* every line a note: "- [n] kind | tag | fact" */
        for (char *line = text; ok && *line; ) {
            char *nl = strchr(line, '\n');
            if (!nl) break;
            ok &= !strncmp(line, "- [", 3) && strstr(line, " | ") != NULL;
            line = nl + 1;
        }
        ocd_sum_buf out = { 0 };
        int dropped = 0;
        ok &= ocd_sum_parse_notes(text, &l, &out, &dropped, 3) >= 0;
        ocd_sum_buf_free(&out);
    }
    ok &= ended >= 1;
    free(lg);
    sk_grammar_free(g);
    sk_sampler_free(s);
    ocd_sum_buf_free(&pr); ocd_sum_buf_free(&gr);
    ocd_sum_lines_free(&l);
    sk_tokenizer_free(t);
    sk_close(f);
    return ok;
}

static void test_forced_answer(void) { CHECK(forced_answer_checks()); }

int run_sum_grammar_tests(void) {
    printf("sum_grammar: the summary core's grammars in sumkit, and answers chosen under them\n");
    test_builder_grammar();
    test_forced_answer();
    return failures;
}
