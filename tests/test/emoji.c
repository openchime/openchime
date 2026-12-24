/* The emoji catalogue and skin tones (libs/ocapp/src/oca/complete.c).
 *
 * The catalogue had no test at all while it was 179 entries; expanding it to
 * 800-odd is exactly the change that can silently break a shortcode somebody
 * already sent, so the invariants are written down here rather than assumed. */

#include "oca/complete.h"
#include "check.h"

#include <string.h>
#include <ctype.h>
#include <stdio.h>

/* Is `s` well-formed UTF-8? A mis-typed hex escape in the table produces a
 * plausible-looking C string that renders as a replacement character, which no
 * other check would catch. */
static int valid_utf8(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        int n;
        if (*p < 0x80) n = 0;
        else if ((*p & 0xE0) == 0xC0) n = 1;
        else if ((*p & 0xF0) == 0xE0) n = 2;
        else if ((*p & 0xF8) == 0xF0) n = 3;
        else return 0;
        for (int i = 0; i < n; i++)
            if ((p[1 + i] & 0xC0) != 0x80) return 0;
        p += n + 1;
    }
    return 1;
}

static void test_catalogue_integrity(void) {
    size_t n = 0;
    const oca_emoji *all = oca_emoji_all(&n);
    CHECK(all != NULL);

    /* The item this expansion closes said "179 entries"; the point of the work
     * is that it is now a catalogue rather than a sample. */
    CHECK(n > 700);
    CHECK(n <= OCA_EMOJI_MAX);   /* the bound every caller sizes a buffer by */

    int bad_name = 0, bad_emoji = 0, bad_cat = 0, dup = 0, toned = 0;
    for (size_t i = 0; i < n; i++) {
        const char *nm = all[i].name;
        if (!nm || !nm[0]) { bad_name++; continue; }
        for (const char *p = nm; *p; p++)
            if (!(islower((unsigned char)*p) || isdigit((unsigned char)*p) || *p == '_'))
                { bad_name++; break; }
        if (!all[i].emoji || !all[i].emoji[0] || !valid_utf8(all[i].emoji)) bad_emoji++;
        if (!all[i].keywords || !valid_utf8(all[i].keywords)) bad_emoji++;
        if (all[i].category >= OCA_EMOJI_CAT_COUNT) bad_cat++;
        if (all[i].tonable) toned++;
        /* Shortcodes are the identity: two rows with one name means one of them
         * is unreachable through oca_emoji_by_name. */
        for (size_t j = i + 1; j < n; j++)
            if (strcmp(all[i].name, all[j].name) == 0) { dup++; break; }
    }
    CHECK(bad_name == 0);
    CHECK(bad_emoji == 0);
    CHECK(bad_cat == 0);
    CHECK(dup == 0);
    CHECK(toned > 40);          /* the gestures/people that take a tone */

    /* Categories are contiguous and in order, which is what lets a picker emit
     * section headers by walking the table once (the reason for the ordering). */
    int out_of_order = 0;
    for (size_t i = 1; i < n; i++)
        if (all[i].category < all[i - 1].category) out_of_order++;
    CHECK(out_of_order == 0);
    for (uint8_t c = 0; c < OCA_EMOJI_CAT_COUNT; c++)
        CHECK(oca_emoji_category_name(c)[0] != '\0');
    CHECK(oca_emoji_category_name(OCA_EMOJI_CAT_COUNT)[0] == '\0');
}

/* Every shortcode that shipped in the 179-entry catalogue must still resolve.
 * A message stored last week with `:sweat_smile:` renders from the same table,
 * so dropping or renaming a shortcode silently breaks existing history. These
 * are the ones the expansion renamed or nearly lost. */
/* Both names resolve, to the same character. NULL-safe on purpose (see below). */
static int same_emoji(const char *a, const char *b) {
    const char *ea = oca_emoji_by_name(a), *eb = oca_emoji_by_name(b);
    return ea && eb && strcmp(ea, eb) == 0;
}

static void test_shipped_shortcodes_still_resolve(void) {
    static const char *const shipped[] = {
        /* renamed, kept as aliases */
        "slightly_smiling", "neutral", "zipper_mouth", "nerd", "hot", "cold",
        "woozy", "upside_down", "melting", "shushing", "salute", "party_face",
        "hand", "person", "sun", "wine", "confetti", "medal", "chart_down",
        "inbox", "outbox", "phone", "floppy", "alarm", "money", "check",
        "heavy_check", "eyes_symbol",
        /* nearly dropped outright */
        "sweat_smile", "brain", "popcorn", "pushpin",
        /* a sample of the ones that never moved */
        "smile", "joy", "fire", "tada", "eyes", "rocket", "thumbsup", "heart",
    };
    for (size_t i = 0; i < sizeof shipped / sizeof *shipped; i++) {
        const char *e = oca_emoji_by_name(shipped[i]);
        if (!e) printf("  shortcode stopped resolving: %s\n", shipped[i]);
        CHECK(e != NULL && e[0] != '\0');
    }

    /* An alias resolves to exactly what its modern spelling does. Compared
     * through a helper because CHECK records and continues: a bare
     * strcmp(oca_emoji_by_name(...), ...) turns the very failure this test exists
     * to catch into a segfault that takes the whole suite with it. */
    CHECK(same_emoji("nerd", "nerd_face"));
    CHECK(same_emoji("check", "white_check_mark"));
    CHECK(same_emoji("hand", "raised_hand"));

    /* Aliases are NOT in the catalogue: a picker must not show one glyph twice. */
    size_t n = 0;
    const oca_emoji *all = oca_emoji_all(&n);
    int alias_in_table = 0;
    for (size_t i = 0; i < n; i++)
        if (strcmp(all[i].name, "nerd") == 0 || strcmp(all[i].name, "check") == 0 ||
            strcmp(all[i].name, "hand") == 0) alias_in_table++;
    CHECK(alias_in_table == 0);

    CHECK(oca_emoji_by_name("no_such_emoji_at_all") == NULL);
    CHECK(oca_emoji_by_name("") == NULL);
    CHECK(oca_emoji_by_name(NULL) == NULL);
}

/* Find a catalogue entry by name (the struct, not just the character). */
static const oca_emoji *entry(const char *name) {
    size_t n = 0;
    const oca_emoji *all = oca_emoji_all(&n);
    for (size_t i = 0; i < n; i++)
        if (strcmp(all[i].name, name) == 0) return &all[i];
    return NULL;
}

static void test_skin_tones(void) {
    char buf[64];

    const oca_emoji *wave = entry("wave");
    CHECK(wave != NULL && wave->tonable);
    if (!wave) return;

    /* The default leaves the base alone — so a caller may apply the user's tone
     * to everything without first asking whether it applies. */
    CHECK(oca_emoji_with_tone(wave, OCA_SKIN_DEFAULT, buf, sizeof buf) > 0);
    CHECK(strcmp(buf, wave->emoji) == 0);

    /* A real tone appends the Fitzpatrick modifier: U+1F3FD is F0 9F 8F BD. */
    size_t len = oca_emoji_with_tone(wave, OCA_SKIN_MEDIUM, buf, sizeof buf);
    CHECK(len == strlen(wave->emoji) + 4);
    CHECK(memcmp(buf, wave->emoji, strlen(wave->emoji)) == 0);
    CHECK(memcmp(buf + strlen(wave->emoji), "\xf0\x9f\x8f\xbd", 4) == 0);
    CHECK(valid_utf8(buf));

    /* Each of the five is distinct, and none equals the base. */
    char seen[OCA_SKIN_COUNT][64];
    for (uint8_t t = 0; t < OCA_SKIN_COUNT; t++) {
        CHECK(oca_emoji_with_tone(wave, t, seen[t], sizeof seen[t]) > 0);
        CHECK(oca_emoji_skin_name(t)[0] != '\0');
    }
    int clash = 0;
    for (uint8_t a = 0; a < OCA_SKIN_COUNT; a++)
        for (uint8_t b = (uint8_t)(a + 1); b < OCA_SKIN_COUNT; b++)
            if (strcmp(seen[a], seen[b]) == 0) clash++;
    CHECK(clash == 0);
    CHECK(oca_emoji_skin_name(OCA_SKIN_COUNT)[0] == '\0');

    /* A variation selector is replaced, not kept: U+270C U+FE0F + a modifier is
     * not a well-formed sequence, and the modifier already implies the emoji
     * presentation the selector was asking for. */
    const oca_emoji *v = entry("v");
    CHECK(v != NULL && v->tonable);
    if (v) {
        size_t blen = strlen(v->emoji);
        CHECK(blen >= 3 && memcmp(v->emoji + blen - 3, "\xef\xb8\x8f", 3) == 0);
        len = oca_emoji_with_tone(v, OCA_SKIN_DARK, buf, sizeof buf);
        CHECK(len == blen - 3 + 4);
        CHECK(memcmp(buf + blen - 3, "\xf0\x9f\x8f\xbf", 4) == 0);
        CHECK(valid_utf8(buf));
    }

    /* Something that is not a person keeps its own colour whatever is asked. */
    const oca_emoji *fire = entry("fire");
    CHECK(fire != NULL && !fire->tonable);
    if (fire) {
        CHECK(oca_emoji_with_tone(fire, OCA_SKIN_DARK, buf, sizeof buf) > 0);
        CHECK(strcmp(buf, fire->emoji) == 0);
    }

    /* A ZWJ sequence is deliberately not tonable: appending a modifier after
     * the whole sequence is a different operation and produces nonsense. */
    const oca_emoji *tech = entry("technologist");
    CHECK(tech != NULL && !tech->tonable);

    /* Out of range behaves as default rather than reading past the table. */
    CHECK(oca_emoji_with_tone(wave, 99, buf, sizeof buf) > 0);
    CHECK(strcmp(buf, wave->emoji) == 0);

    /* No room is reported, not truncated into invalid UTF-8. */
    char tiny[3];
    CHECK(oca_emoji_with_tone(wave, OCA_SKIN_LIGHT, tiny, sizeof tiny) == 0);
    CHECK(oca_emoji_with_tone(wave, OCA_SKIN_LIGHT, buf, 0) == 0);
    CHECK(oca_emoji_with_tone(NULL, OCA_SKIN_LIGHT, buf, sizeof buf) == 0);
}

static void test_search(void) {
    const oca_emoji *hits[OCA_EMOJI_MAX];

    /* Browsing returns the whole catalogue — the case a fixed 256-entry hit
     * buffer used to truncate, dropping entire trailing categories. */
    size_t n = 0;
    oca_emoji_all(&n);
    CHECK(oca_emoji_search(NULL, hits, OCA_EMOJI_MAX) == n);
    CHECK(oca_emoji_search("", hits, OCA_EMOJI_MAX) == n);

    /* `max` is honoured. */
    CHECK(oca_emoji_search(NULL, hits, 10) == 10);

    /* Word-prefix, not substring: "art" finds :art: but not :heart:. */
    size_t k = oca_emoji_search("art", hits, OCA_EMOJI_MAX);
    CHECK(k > 0);
    int saw_art = 0, saw_heart = 0;
    for (size_t i = 0; i < k; i++) {
        if (strcmp(hits[i]->name, "art") == 0) saw_art = 1;
        if (strcmp(hits[i]->name, "heart") == 0) saw_heart = 1;
    }
    CHECK(saw_art);
    CHECK(!saw_heart);

    /* Keywords are searched, so a name nobody guesses is still reachable. */
    k = oca_emoji_search("celebrate", hits, OCA_EMOJI_MAX);
    int saw_tada = 0;
    for (size_t i = 0; i < k; i++) if (strcmp(hits[i]->name, "tada") == 0) saw_tada = 1;
    CHECK(saw_tada);

    CHECK(oca_emoji_search("zzzzznope", hits, OCA_EMOJI_MAX) == 0);
}

/* The emoji a person uses (REQ-265): what "Frequently used" is drawn from. */
static void test_emoji_usage(void) {
    oca_emoji_usage u; memset(&u, 0, sizeof u);
    const char *r[OCA_EMOJI_FREQUENT_SHOW];

    /* Noting moves to the front and counts; noting again does not duplicate. */
    oca_emoji_usage_note(&u, "fire");
    oca_emoji_usage_note(&u, "tada");
    oca_emoji_usage_note(&u, "fire");
    CHECK(u.n == 2);
    CHECK(strcmp(u.v[0].key, "fire") == 0 && u.v[0].count == 2);
    CHECK(strcmp(u.v[1].key, "tada") == 0 && u.v[1].count == 1);
    oca_emoji_usage_note(&u, ":partyparrot:");             /* a workspace emoji */
    CHECK(u.n == 3 && strcmp(u.v[0].key, ":partyparrot:") == 0);
    oca_emoji_usage_note(&u, "");                          /* not keys */
    oca_emoji_usage_note(&u, "has space");
    oca_emoji_usage_note(&u, ":half");
    CHECK(u.n == 3);

    /* Ranking: the last used first, then by count, a tie to the more recent;
     * at most OCA_EMOJI_FREQUENT_SHOW, and never more than the list holds. */
    memset(&u, 0, sizeof u);
    for (int i = 0; i < 3; i++) oca_emoji_usage_note(&u, "a");
    for (int i = 0; i < 2; i++) oca_emoji_usage_note(&u, "b");
    oca_emoji_usage_note(&u, "c");
    oca_emoji_usage_note(&u, "d");                         /* d c b a: counts 1 1 2 3 */
    size_t k = oca_emoji_usage_rank(&u, r, OCA_EMOJI_FREQUENT_SHOW);
    CHECK(k == 4);
    CHECK(k == 4 && strcmp(r[0], "d") == 0 && strcmp(r[1], "a") == 0 &&
          strcmp(r[2], "b") == 0 && strcmp(r[3], "c") == 0);
    CHECK(oca_emoji_usage_rank(&u, r, 2) == 2);
    memset(&u, 0, sizeof u);
    char key[16];
    for (int i = 0; i < 20; i++) { snprintf(key, sizeof key, "e%d", i); oca_emoji_usage_note(&u, key); }
    CHECK(oca_emoji_usage_rank(&u, r, OCA_EMOJI_FREQUENT_SHOW) == OCA_EMOJI_FREQUENT_SHOW);
    CHECK(oca_emoji_usage_rank(&u, r, 0) == 0);

    /* Full: the 25th evicts the lowest count, the oldest of a tie, and is kept. */
    memset(&u, 0, sizeof u);
    for (int i = 0; i < OCA_EMOJI_USES_MAX; i++) {
        snprintf(key, sizeof key, "k%d", i);
        oca_emoji_usage_note(&u, key);
        if (i != 3 && i != 7) oca_emoji_usage_note(&u, key);   /* k3 and k7 used once */
    }
    CHECK(u.n == OCA_EMOJI_USES_MAX);
    oca_emoji_usage_note(&u, "newest");
    CHECK(u.n == OCA_EMOJI_USES_MAX && strcmp(u.v[0].key, "newest") == 0);
    int has3 = 0, has7 = 0;
    for (int i = 0; i < u.n; i++) {
        if (strcmp(u.v[i].key, "k3") == 0) has3 = 1;
        if (strcmp(u.v[i].key, "k7") == 0) has7 = 1;
    }
    CHECK(!has3 && has7);                                  /* k3 the older of the two */
    oca_emoji_usage_note(&u, "newer");                      /* now the lowest are k7 and "newest" */
    int hasnewest = 0; has7 = 0;
    for (int i = 0; i < u.n; i++) {
        if (strcmp(u.v[i].key, "k7") == 0) has7 = 1;
        if (strcmp(u.v[i].key, "newest") == 0) hasnewest = 1;
    }
    CHECK(!has7 && hasnewest && strcmp(u.v[0].key, "newer") == 0);

    /* Past 99 every count halves, rounding up, and the order stays. */
    memset(&u, 0, sizeof u);
    for (int i = 0; i < 5; i++) oca_emoji_usage_note(&u, "low");
    for (int i = 0; i < 99; i++) oca_emoji_usage_note(&u, "hot");
    CHECK(u.v[0].count == 99 && u.v[1].count == 5);
    oca_emoji_usage_note(&u, "hot");
    CHECK(strcmp(u.v[0].key, "hot") == 0 && u.v[0].count == 51);   /* 99 -> 50, then +1 */
    CHECK(strcmp(u.v[1].key, "low") == 0 && u.v[1].count == 3);    /* 5 -> 3 */

    /* Encode then parse is the identity. */
    memset(&u, 0, sizeof u);
    oca_emoji_usage_note(&u, "+1");
    oca_emoji_usage_note(&u, "fire"); oca_emoji_usage_note(&u, "fire");
    oca_emoji_usage_note(&u, ":parrot:");
    char enc[OCW_SETTING_VALUE_MAX];
    size_t el = oca_emoji_usage_encode(&u, enc, sizeof enc);
    CHECK(el == strlen(enc) && strcmp(enc, ":parrot:=1,fire=2,+1=1") == 0);
    oca_emoji_usage back; oca_emoji_usage_parse(&back, enc);
    CHECK(back.n == u.n);
    for (int i = 0; i < u.n && i < back.n; i++)
        CHECK(strcmp(back.v[i].key, u.v[i].key) == 0 && back.v[i].count == u.v[i].count);

    /* 24 longest keys stay within a setting, and parse back to the most recent. */
    memset(&u, 0, sizeof u);
    for (int i = OCA_EMOJI_USES_MAX - 1; i >= 0; i--) {
        char lk[OCA_EMOJI_USE_KEY];
        memset(lk, 'a' + (i % 26), OCA_EMOJI_USE_KEY - 1);
        lk[OCA_EMOJI_USE_KEY - 1] = '\0';
        snprintf(lk + OCA_EMOJI_USE_KEY - 4, 4, "%03u", (unsigned)i % 1000u);
        for (int c = 0; c < 99 && i == 0; c++) oca_emoji_usage_note(&u, lk);
        if (i) oca_emoji_usage_note(&u, lk);
    }
    CHECK(u.n == OCA_EMOJI_USES_MAX);
    el = oca_emoji_usage_encode(&u, enc, sizeof enc);
    CHECK(el < OCW_SETTING_VALUE_MAX && el == strlen(enc));
    oca_emoji_usage_parse(&back, enc);
    CHECK(back.n > 0 && back.n < u.n);
    for (int i = 0; i < back.n; i++) CHECK(strcmp(back.v[i].key, u.v[i].key) == 0);
    CHECK(back.v[0].count == u.v[0].count);

    /* Empty, NULL and malformed values: nothing crashes, the good ones are kept. */
    oca_emoji_usage_parse(&back, NULL);
    CHECK(back.n == 0);
    oca_emoji_usage_parse(&back, "");
    CHECK(back.n == 0);
    oca_emoji_usage_parse(&back, ",,=,fire,=3,tada=0,cat=100,dog=x,bad key=2,ok=7,ok=8,:x=2,heart=12,");
    CHECK(back.n == 2);
    CHECK(back.n == 2 && strcmp(back.v[0].key, "ok") == 0 && back.v[0].count == 7 &&
          strcmp(back.v[1].key, "heart") == 0 && back.v[1].count == 12);
    oca_emoji_usage_parse(&back, "garbage");
    CHECK(back.n == 0);
}

/* A message of only emoji: counted, with tones and variation selectors; text,
 * a mix or too many is not. As text: each by its name, the rest as it was. */
static void test_emoji_only(void) {
    CHECK(oca_emoji_only("\xf0\x9f\x8e\x89\xf0\x9f\x8e\x89", 8) == 2);                 /* 🎉🎉 */
    CHECK(oca_emoji_only(" \xf0\x9f\x8e\x89 \n", 7) == 1);
    CHECK(oca_emoji_only("\xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd", 8) == 1);                 /* 👍🏽 */
    CHECK(oca_emoji_only("\xe2\x9d\xa4", 3) == 1);                                        /* ❤ without FE0F */
    CHECK(oca_emoji_only("\xe2\x9d\xa4\xef\xb8\x8f", 6) == 1);
    CHECK(oca_emoji_only("\xf0\x9f\x8e\x89 done", 9) == 0);
    CHECK(oca_emoji_only("", 0) == 0 && oca_emoji_only("hello", 5) == 0);
    char many[24 * 4 + 1]; size_t at = 0;
    for (int i = 0; i < 24; i++) { memcpy(many + at, "\xf0\x9f\x8e\x89", 4); at += 4; }
    CHECK(oca_emoji_only(many, 23 * 4) == 23 && oca_emoji_only(many, 24 * 4) == 0);
    char out[128];
    CHECK(oca_emoji_text("\xf0\x9f\x8e\x89 done", 9, out, sizeof out) > 0 && !strcmp(out, ":tada: done"));
    CHECK(oca_emoji_text("ok \xf0\x9f\x91\x8d\xf0\x9f\x8f\xbd!", 12, out, sizeof out) > 0 && !strcmp(out, "ok :thumbsup::skin-tone-4:!"));
    CHECK(oca_emoji_text("plain", 5, out, sizeof out) == 5 && !strcmp(out, "plain"));
}

int run_emoji_tests(void) {
    printf("test_emoji: catalogue integrity (names, UTF-8, categories, duplicates),\n");
    printf("            shipped shortcodes still resolve, skin tones, search, usage\n");
    test_catalogue_integrity();
    test_shipped_shortcodes_still_resolve();
    test_skin_tones();
    test_search();
    test_emoji_usage();
    test_emoji_only();
    return failures;
}
