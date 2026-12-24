/* Colours on a 256-colour terminal (tk/theme.h): the cell nearest one that has no cell of its
 * own, over the cube and the grey ramp. */

#include "check.h"
#include "tk/theme.h"

#include <stdio.h>

static void test_nearest_cell(void) {
    static const struct { uint32_t rgb; int cell; } K[] = {
        /* The channel colours: blue, indigo, violet, pink, teal, cyan, slate, brown. */
        { 0x60A5FA, 75 }, { 0x818CF8, 105 }, { 0xA78BFA, 141 }, { 0xF472B6, 205 }, { 0x2DD4BF, 43 }, { 0x22D3EE, 45 }, { 0x94A3B8, 109 }, { 0xC8946A, 173 },
        /* The ends, a grey between the cube's, and a cell's own colour: the lower of two the same. */
        { 0x000000, 16 }, { 0xFFFFFF, 231 }, { 0x808080, 244 }, { 0x5F87AF, 67 }, { 0x080808, 232 }, { 0xEEEEEE, 255 },
    };
    for (size_t i = 0; i < sizeof K / sizeof K[0]; i++) {
        int got = (int)tk_theme_nearest256(K[i].rgb);
        if (got != K[i].cell) printf("    #%06X is cell %d, not %d\n", (unsigned)K[i].rgb, got, K[i].cell);
        CHECK(got == K[i].cell);
    }
}

int run_tktheme_tests(void) {
    printf("tktheme: the 256-colour cell nearest a colour\n");
    test_nearest_cell();
    return failures;
}
