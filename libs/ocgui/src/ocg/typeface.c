/*
 * OpenChime GUI — the interface font (ARCH-97, ARCH-108). See typeface.h.
 */

#include "ocg/typeface.h"

#include <math.h>
#include <stddef.h>

const ocg_typeface ocg_typefaces[OCG_TYPEFACE_COUNT] = {
    [OCG_TYPEFACE_DEFAULT] = { "Default (Segoe UI)", "Segoe UI"   },
    [OCG_TYPEFACE_VERDANA] = { "Verdana",            "Verdana"    },
    [OCG_TYPEFACE_CALIBRI] = { "Calibri",            "Calibri"    },
    [OCG_TYPEFACE_SITKA]   = { "Sitka",              "Sitka Text" },
};

const char *ocg_typeface_default(ocg_typeface_present_fn present, void *user) {
    /* The system's substitute for a missing "Segoe UI Variable Text" is not
     * necessarily Segoe UI, so it is asked for only where it is present. */
    return present && present(user, "Segoe UI Variable Text") ? "Segoe UI Variable Text" : "Segoe UI";
}

const char *ocg_typeface_resolve_family(const char *family, ocg_typeface_present_fn present,
                                       void *user, int *fell_back) {
    if (fell_back) *fell_back = 0;
    if (family && family[0] && present && present(user, family)) return family;
    if (fell_back) *fell_back = 1;
    return ocg_typeface_default(present, user);
}

const char *ocg_typeface_resolve(int choice, ocg_typeface_present_fn present, void *user,
                                int *fell_back) {
    if (choice <= OCG_TYPEFACE_DEFAULT || choice >= OCG_TYPEFACE_COUNT) {
        /* Default is the platform's own family, whichever of the two it has. */
        if (fell_back) *fell_back = 0;
        return ocg_typeface_default(present, user);
    }
    return ocg_typeface_resolve_family(ocg_typefaces[choice].family, present, user, fell_back);
}

void ocg_typeface_pin(float size, float ascent_em, float cap_em,
                     float *line_h, float *baseline) {
    if (!(ascent_em > 0.0f) || !(cap_em > 0.0f)) {
        ascent_em = OCG_TYPEFACE_SEGOE_ASC;
        cap_em = OCG_TYPEFACE_SEGOE_CAP;
    }
    /* The 0.02 keeps a size whose ascent lands a hair over a whole DIP (float
     * noise in size x text scale) from taking a whole extra row. */
    *baseline = ceilf(ascent_em * size - 0.02f);
    *line_h = roundf(2.0f * *baseline - cap_em * size);
}
