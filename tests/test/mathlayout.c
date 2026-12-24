/* Formulas laid out for drawing (MARKDOWN.md §1f): the subset is taken, laid
 * out where it belongs, and everything else is refused rather than guessed. */

#include "check.h"
#include "oct/mathlayout.h"

#include <stdio.h>
#include <string.h>

/* Every character half the size wide: widths a check can work out. */
static float measure(void *user, const char *t, float size, int italic) {
    (void)italic;
    int *calls = user;
    if (calls) (*calls)++;
    float n = 0;
    for (const unsigned char *p = (const unsigned char *)t; *p; p++) if ((*p & 0xC0) != 0x80) n++;
    return n * size * 0.5f;
}

static oct_math_box g_b;

static int lay(const char *src, int display) {
    return oct_math_layout(src, strlen(src), 20.0f, display, measure, NULL, &g_b);
}

/* The item showing `text`, or NULL. */
static const oct_math_item *text_item(const char *text) {
    for (int i = 0; i < g_b.n; i++)
        if (g_b.item[i].kind == OCT_MATH_TEXT && !strcmp(g_b.item[i].text, text)) return &g_b.item[i];
    return NULL;
}

static int count(int kind) {
    int k = 0;
    for (int i = 0; i < g_b.n; i++) k += g_b.item[i].kind == kind;
    return k;
}

static void test_subset(void) {
    static const char *ok[] = {
        "x", "x^2", "a_i", "x_i^2", "x^{n+1}", "\\frac{a}{b}", "\\frac12", "\\sqrt{x}", "\\sqrt[3]{x}",
        "\\alpha + \\beta = \\Omega", "a \\pm b \\times c \\cdot d", "a \\leq b \\geq c \\neq d \\approx e",
        "\\infty", "\\sum_{i=1}^{n} i", "\\int_0^1 f(x) dx", "\\prod_k a_k", "{a+b}^2",
        "\\left( \\frac{a}{b} \\right)", "\\left[ x \\right.", "\\left| x \\right|", "e^{i\\pi} + 1 = 0",
        "f'(x)", "3.14", "π r^2",
    };
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        int got = lay(ok[i], 0);
        if (!got) printf("  refused: %s\n", ok[i]);
        CHECK(got == 1 && g_b.n > 0 && g_b.w > 0 && g_b.ascent > 0);
    }
    static const char *bad[] = {
        "\\begin{matrix} a \\end{matrix}", "a & b", "\\frac{a}", "x^", "{a", "a}", "x^2^3", "x_1_2",
        "\\left( x", "\\left( x \\right", "\\left\\{ x \\right\\}", "\\unknown", "\\sqrt[3 x", "a \\\\ b",
        "50%", "#", "~", "",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        int got = lay(bad[i], 0);
        if (got) printf("  taken: %s\n", bad[i]);
        CHECK(got == 0 && g_b.n == 0);
    }
    /* Too deep, or too long: refused, not overrun. */
    char deep[200] = "";
    for (int i = 0; i < 40; i++) strcat(deep, "{");
    strcat(deep, "x");
    for (int i = 0; i < 40; i++) strcat(deep, "}");
    CHECK(lay(deep, 0) == 0);
    char many[1200] = "";
    for (int i = 0; i < 200; i++) strcat(many, "x+");
    strcat(many, "x");
    CHECK(lay(many, 0) == 0);
    static char huge[OCT_MATH_SRC_MAX + 10];
    memset(huge, 'x', sizeof huge - 1);
    CHECK(oct_math_layout(huge, sizeof huge - 1, 20.0f, 0, measure, NULL, &g_b) == 0);
}

static void test_placement(void) {
    const oct_math_item *x = NULL, *two = NULL, *a = NULL, *b = NULL, *i = NULL;
    /* A superscript is smaller, raised, after its base. */
    CHECK(lay("x^2", 0) && (x = text_item("x")) && (two = text_item("2")));
    CHECK(x && two && two->size < x->size && two->y < x->y && two->x > x->x && x->italic && !two->italic);
    /* A subscript is lowered. */
    CHECK(lay("a_i", 0) && (a = text_item("a")) && (i = text_item("i")) && i->y > a->y && i->size < a->size);
    /* A fraction: its numerator above a rule, its denominator below, both centred on it. */
    CHECK(lay("\\frac{a}{123}", 0) && count(OCT_MATH_RULE) == 1);
    a = text_item("a"); b = text_item("123");
    const oct_math_item *r = NULL;
    for (int k = 0; k < g_b.n; k++) if (g_b.item[k].kind == OCT_MATH_RULE) r = &g_b.item[k];
    CHECK(a && b && r && a->y < r->y && b->y > r->y + r->h && g_b.descent > 0);
    if (a && b && r) {
        float ac = a->x + measure(NULL, "a", a->size, 0) / 2, bc = b->x + measure(NULL, "123", b->size, 0) / 2;
        CHECK(ac - bc < 1.0f && bc - ac < 1.0f && r->x <= b->x && r->x + r->w >= b->x + measure(NULL, "123", b->size, 0));
    }
    /* Inline, its parts are smaller; on its own line, the size of the text. */
    CHECK(lay("\\frac{a}{b}", 0) && text_item("a")->size < 20.0f);
    CHECK(lay("\\frac{a}{b}", 1) && text_item("a")->size == 20.0f);
    /* A root: the sign drawn as three strokes, the body after it and under its bar. */
    CHECK(lay("\\sqrt{x}", 0) && count(OCT_MATH_LINE) == 3 && (x = text_item("x")));
    float bar_y = 0, bar_end = 0;
    for (int k = 0; k < g_b.n; k++)
        if (g_b.item[k].kind == OCT_MATH_LINE && g_b.item[k].h == 0) { bar_y = g_b.item[k].y; bar_end = g_b.item[k].x + g_b.item[k].w; }
    CHECK(x && bar_y < x->y - x->size * 0.6f && bar_end >= x->x + measure(NULL, "x", x->size, 0));
    /* Its index small, up by the sign. */
    CHECK(lay("\\sqrt[3]{x}", 0) && text_item("3") && text_item("3")->size < 20.0f * 0.6f && text_item("3")->y < 0);
    /* Greek letters and operators, as their characters. */
    CHECK(lay("\\alpha \\leq \\Omega", 0) && text_item("\xCE\xB1") && text_item("\xE2\x89\xA4") && text_item("\xCE\xA9"));
    CHECK(text_item("\xCE\xB1")->italic && !text_item("\xCE\xA9")->italic);
    /* An operator is spaced; a leading minus is a sign, and is not. */
    CHECK(lay("a-b", 0));
    float spaced = g_b.w;
    CHECK(lay("-ab", 0) && spaced > g_b.w + 5.0f);
    CHECK(lay("-x", 0) && text_item("\xE2\x88\x92") && text_item("x")->x - text_item("\xE2\x88\x92")->x < 11.0f);
    /* Delimiters grow to what they enclose. */
    CHECK(lay("\\left( \\frac{a}{b} \\right)", 1) && text_item("(") && text_item(")") && text_item("(")->size > 20.0f);
    CHECK(lay("\\left( x \\right)", 0) && text_item("(")->size == 20.0f);
    /* A sum is larger on its own line than in one. */
    CHECK(lay("\\sum x", 1));
    float big = text_item("\xE2\x88\x91")->size;
    CHECK(lay("\\sum x", 0) && big > text_item("\xE2\x88\x91")->size);
    /* Everything within the box it reports. */
    CHECK(lay("\\left( \\frac{\\sqrt[3]{x^2}}{y_i} \\right) + \\sum_{k=0}^{n} k", 1));
    for (int k = 0; k < g_b.n; k++) {
        const oct_math_item *it = &g_b.item[k];
        if (it->kind != OCT_MATH_TEXT) continue;
        CHECK(it->x >= 0 && it->x + measure(NULL, it->text, it->size, 0) <= g_b.w + 0.01f &&
              it->y - it->size * 0.72f >= -g_b.ascent - 0.01f && it->y + it->size * 0.22f <= g_b.descent + 0.01f);
    }
    /* The caller measures every piece of text. */
    int calls = 0;
    CHECK(oct_math_layout("x^2 + y", 7, 20.0f, 0, measure, &calls, &g_b) == 1 && calls == 4);
}

int run_mathlayout_tests(void) {
    int before = failures;
    test_subset();
    test_placement();
    printf("test_mathlayout: the subset taken and the rest refused, too deep or long refused, scripts, fractions, "
           "roots, Greek letters, operators, delimiters and sums placed\n");
    return failures - before;
}
