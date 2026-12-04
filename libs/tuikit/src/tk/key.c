/*
 * tuikit — tk_key. See tk/key.h.
 */

#include "tk/key.h"
#include "tk/theme.h"
#include "tk/draw.h"
#include "tk/style.h"

#include <stdio.h>
#include <string.h>

int tk_help_footer(int y, int x0, int x1, const tk_binding *b, int n,
                   tk_attr fg, tk_attr bg) {
    int x = x0;
    tk_fill(y, x0, x1, bg);
    x = tk_text(x, y, x1, " ", fg, bg);
    int first = 1;
    for (int i = 0; i < n && x < x1; i++) {
        if (!b[i].enabled) continue;
        if (!first) x = tk_text(x, y, x1, " \xc2\xb7 ", fg, bg);   /* " · " */
        first = 0;
        char item[96];
        if (b[i].help_desc && b[i].help_desc[0])
            snprintf(item, sizeof item, "%s %s", b[i].help_key ? b[i].help_key : "", b[i].help_desc);
        else
            snprintf(item, sizeof item, "%s", b[i].help_key ? b[i].help_key : "");
        x = tk_text(x, y, x1, item, fg, bg);
    }
    return x;
}

