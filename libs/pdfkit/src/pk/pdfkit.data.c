/*
 * The data compiled in: the twelve Liberation faces, Noto Sans Symbols 2 and Adobe's
 * CMaps, made into C by the build (tools/make/libs.mk).
 */
#include "pk/pdfkit.h"

#include <string.h>

extern const unsigned char pk_res_LiberationSans_Regular[];
extern const size_t pk_res_LiberationSans_Regular_len;
extern const unsigned char pk_res_LiberationSans_Bold[];
extern const size_t pk_res_LiberationSans_Bold_len;
extern const unsigned char pk_res_LiberationSans_Italic[];
extern const size_t pk_res_LiberationSans_Italic_len;
extern const unsigned char pk_res_LiberationSans_BoldItalic[];
extern const size_t pk_res_LiberationSans_BoldItalic_len;
extern const unsigned char pk_res_LiberationSerif_Regular[];
extern const size_t pk_res_LiberationSerif_Regular_len;
extern const unsigned char pk_res_LiberationSerif_Bold[];
extern const size_t pk_res_LiberationSerif_Bold_len;
extern const unsigned char pk_res_LiberationSerif_Italic[];
extern const size_t pk_res_LiberationSerif_Italic_len;
extern const unsigned char pk_res_LiberationSerif_BoldItalic[];
extern const size_t pk_res_LiberationSerif_BoldItalic_len;
extern const unsigned char pk_res_LiberationMono_Regular[];
extern const size_t pk_res_LiberationMono_Regular_len;
extern const unsigned char pk_res_LiberationMono_Bold[];
extern const size_t pk_res_LiberationMono_Bold_len;
extern const unsigned char pk_res_LiberationMono_Italic[];
extern const size_t pk_res_LiberationMono_Italic_len;
extern const unsigned char pk_res_LiberationMono_BoldItalic[];
extern const size_t pk_res_LiberationMono_BoldItalic_len;
extern const unsigned char pk_res_NotoSansSymbols2_Regular[];
extern const size_t pk_res_NotoSansSymbols2_Regular_len;
extern const unsigned char pk_res_cmaps[];
extern const size_t pk_res_cmaps_len;

const uint8_t *pk_bundled_data(void *data_ctx, const char *name, size_t *len) {
    static const struct { const char *name; const unsigned char *p; const size_t *len; } HAVE[] = {
        { "LiberationSans-Regular", pk_res_LiberationSans_Regular, &pk_res_LiberationSans_Regular_len },
        { "LiberationSans-Bold", pk_res_LiberationSans_Bold, &pk_res_LiberationSans_Bold_len },
        { "LiberationSans-Italic", pk_res_LiberationSans_Italic, &pk_res_LiberationSans_Italic_len },
        { "LiberationSans-BoldItalic", pk_res_LiberationSans_BoldItalic, &pk_res_LiberationSans_BoldItalic_len },
        { "LiberationSerif-Regular", pk_res_LiberationSerif_Regular, &pk_res_LiberationSerif_Regular_len },
        { "LiberationSerif-Bold", pk_res_LiberationSerif_Bold, &pk_res_LiberationSerif_Bold_len },
        { "LiberationSerif-Italic", pk_res_LiberationSerif_Italic, &pk_res_LiberationSerif_Italic_len },
        { "LiberationSerif-BoldItalic", pk_res_LiberationSerif_BoldItalic, &pk_res_LiberationSerif_BoldItalic_len },
        { "LiberationMono-Regular", pk_res_LiberationMono_Regular, &pk_res_LiberationMono_Regular_len },
        { "LiberationMono-Bold", pk_res_LiberationMono_Bold, &pk_res_LiberationMono_Bold_len },
        { "LiberationMono-Italic", pk_res_LiberationMono_Italic, &pk_res_LiberationMono_Italic_len },
        { "LiberationMono-BoldItalic", pk_res_LiberationMono_BoldItalic, &pk_res_LiberationMono_BoldItalic_len },
        { "NotoSansSymbols2", pk_res_NotoSansSymbols2_Regular, &pk_res_NotoSansSymbols2_Regular_len },
        { "cmaps", pk_res_cmaps, &pk_res_cmaps_len },
    };
    const pk_bundle *b = data_ctx;
    *len = 0;
    if (strcmp(name, "NotoSansCJK") == 0 && b) { *len = b->cjk_len; return b->cjk; }
    for (size_t i = 0; i < sizeof HAVE / sizeof HAVE[0]; i++) if (strcmp(HAVE[i].name, name) == 0) { *len = *HAVE[i].len; return HAVE[i].p; }
    return NULL;
}
