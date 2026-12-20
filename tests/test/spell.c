/* Spellcheck (oct/spell.h): which words are known, which are never checked,
 * what is suggested, and a person's own dictionary. */

#include "check.h"
#include "oct/spell.h"

#include <stdio.h>
#include <string.h>

static int known(const char *w) { return oct_spell_known(w, strlen(w)); }

/* The unknown words of `text`, joined by '|'. */
static const char *misses(const char *text) {
    static char out[400];
    oct_spell_miss m[32];
    size_t n = oct_spell_scan(text, strlen(text), m, 32), o = 0;
    out[0] = 0;
    for (size_t i = 0; i < n && i < 32; i++)
        o += (size_t)snprintf(out + o, sizeof out - o, "%s%.*s", i ? "|" : "", (int)m[i].len, text + m[i].start);
    return out;
}

static const char *first_suggestion(const char *w) {
    static char s[OCT_SPELL_SUGGEST_MAX][OCT_SPELL_WORD_MAX];
    return oct_spell_suggest(w, strlen(w), s, OCT_SPELL_SUGGEST_MAX) > 0 ? s[0] : "";
}

static void test_known(void) {
    oct_spell_personal_load(NULL);
    CHECK(known("the") && known("receive") && known("accommodate") && known("don't") && known("don\xE2\x80\x99t"));
    CHECK(known("colour") && known("color"));                       /* both spellings */
    CHECK(known("The") && known("THE") && known("London"));         /* title case and capitals fold */
    CHECK(!known("teh") && !known("recieve") && !known("acommodate"));
    CHECK(known("McDonald") && known("JavaScript"));                /* mixed case, by its lower case */
}

static void test_scan(void) {
    oct_spell_personal_load(NULL);
    CHECK(!strcmp(misses("teh quick brown fox"), "teh"));
    CHECK(!strcmp(misses("I recieve it, Teh end."), "recieve|Teh"));
    /* Never checked: digits, underscores, one letter, mentions, channels,
     * emoji, code, links, and the address before an @. */
    CHECK(!strcmp(misses("abc123 snake_case x @zorbl #frobz :blorp: `qwzx` ```\nzzyx\n```"), ""));
    CHECK(!strcmp(misses("see https://example.com/qwzxv and [frobq](https://x.example/zzq) now"), "frobq"));
    CHECK(!strcmp(misses("mail qwzx@example.com"), ""));
    /* Formulas, inline and as a block, are left alone as code is. */
    CHECK(!strcmp(misses("so $$\\sqrt{qwzx}$$ holds, teh end"), "teh"));
    CHECK(!strcmp(misses("$$\n\\frac{zzyx}{frobq}\n$$"), ""));
    /* Other scripts are not English's to judge. */
    CHECK(!strcmp(misses("\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"), ""));
    /* Apostrophes inside a word belong to it; one at its end does not. */
    CHECK(!strcmp(misses("the dogs' bowls aren't full"), ""));
    /* Offsets are the text's bytes. */
    oct_spell_miss m[2];
    CHECK(oct_spell_scan("ok teh", 6, m, 2) == 1 && m[0].start == 3 && m[0].len == 3);
}

static void test_suggest(void) {
    CHECK(!strcmp(first_suggestion("teh"), "the"));
    CHECK(!strcmp(first_suggestion("recieve"), "receive"));
    CHECK(!strcmp(first_suggestion("acommodate"), "accommodate"));
    CHECK(!strcmp(first_suggestion("Teh"), "The"));                 /* as it was cased */
    CHECK(!strcmp(first_suggestion("TEH"), "THE"));
    char s[OCT_SPELL_SUGGEST_MAX][OCT_SPELL_WORD_MAX];
    int n = oct_spell_suggest("teh", 3, s, OCT_SPELL_SUGGEST_MAX);
    CHECK(n == OCT_SPELL_SUGGEST_MAX);
    for (int i = 0; i < n; i++) CHECK(known(s[i]));
    CHECK(oct_spell_suggest("qqqqqqqqqqqqq", 13, s, 5) == 0);       /* nothing near */
}

static void test_personal(void) {
    char buf[200];
    oct_spell_personal_load(NULL);
    CHECK(!known("frobnicate"));
    CHECK(oct_spell_personal_add("frobnicate", 10) == 1 && known("frobnicate") && known("Frobnicate"));
    CHECK(!strcmp(misses("we frobnicate it"), ""));
    CHECK(oct_spell_personal_add("two words", 9) == 0);
    CHECK(oct_spell_personal_save(buf, sizeof buf) == 10 && !strcmp(buf, "frobnicate"));
    oct_spell_personal_load("zorblax\r\nquuxly\n");
    CHECK(known("zorblax") && known("quuxly") && !known("frobnicate"));
    CHECK(oct_spell_personal_save(buf, sizeof buf) > 0 && !strcmp(buf, "zorblax\nquuxly"));
    /* At most a thousand. */
    oct_spell_personal_load(NULL);
    char w[16];
    int added = 0;
    for (int i = 0; i < 1100; i++) {
        snprintf(w, sizeof w, "zq%c%c%c", 'a' + i % 26, 'a' + (i / 26) % 26, 'a' + (i / 676) % 26);
        added += oct_spell_personal_add(w, strlen(w));
    }
    CHECK(added == OCT_SPELL_PERSONAL_MAX);
    oct_spell_personal_load(NULL);
}

/* A full message box's worth, 4,000 characters: every unknown word in it found. */
static void test_long_message(void) {
    static char text[4001];
    const char *words = "The quick brown fox jumps over teh lazy dog while recieving letters. ";
    size_t n = strlen(words), o = 0, k = 0;
    while (o + n < sizeof text) { memcpy(text + o, words, n); o += n; k++; }
    text[o] = 0;
    oct_spell_miss m[200];
    CHECK(oct_spell_scan(text, o, m, 200) == 2 * k && m[2 * k - 1].start == (k - 1) * n + strlen("The quick brown fox jumps over teh lazy dog while "));
}

int run_spell_tests(void) {
    int before = failures;
    test_known();
    test_scan();
    test_suggest();
    test_personal();
    test_long_message();
    printf("test_spell: known words, case, the kinds never checked, suggestions, the person's own dictionary\n");
    return failures - before;
}
