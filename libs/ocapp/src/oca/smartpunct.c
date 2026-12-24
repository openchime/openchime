/* Smart punctuation as typed (smartpunct.h). */
#include "oca/smartpunct.h"
#include "oca/emoticon.h"   /* oca_text_in_code */

#include <stdio.h>
#include <string.h>

static int opens_after(const char *text, size_t at) {
    if (at == 0) return 1;
    unsigned char p = (unsigned char)text[at - 1];
    if (p == ' ' || p == '\t' || p == '\n' || p == '\r' || p == '(' || p == '[' || p == '{') return 1;
    /* After an opening curly quote: “‘ (E2 80 9C, E2 80 98). */
    if (at >= 3 && (unsigned char)text[at - 3] == 0xE2 && (unsigned char)text[at - 2] == 0x80 &&
        (p == 0x9C || p == 0x98)) return 1;
    return 0;
}

int oca_smart_punct_typed(int on, const char *text, size_t len, size_t caret, unsigned ch,
                          size_t *start, char *out, size_t cap) {
    if (!on || !text || caret > len || !out || cap < 8) return 0;
    if (oca_text_in_code(text, len, caret)) return 0;
    const char *r = NULL;
    size_t back = 0;                       /* how many typed bytes before the caret it takes */
    char prev = caret > 0 ? text[caret - 1] : 0;
    switch (ch) {
    case '"':  r = opens_after(text, caret) ? "\xE2\x80\x9C" : "\xE2\x80\x9D"; break;   /* “ ” */
    case '\'': r = opens_after(text, caret) ? "\xE2\x80\x98" : "\xE2\x80\x99"; break;  /* ‘ ’ */
    case '-':
        if (prev == '-') { r = "\xE2\x80\x94"; back = 1; }          /* — */
        else if (prev == '<') { r = "\xE2\x86\x90"; back = 1; }     /* ← */
        break;
    case '.':
        if (caret >= 2 && prev == '.' && text[caret - 2] == '.') { r = "\xE2\x80\xA6"; back = 2; }   /* … */
        break;
    case '>':
        if (prev == '-') { r = "\xE2\x86\x92"; back = 1; }          /* → */
        else if (prev == '=') { r = "\xE2\x87\x92"; back = 1; }     /* ⇒ */
        break;
    default: break;
    }
    if (!r) return 0;
    if (start) *start = caret - back;
    snprintf(out, cap, "%s", r);
    return 1;
}

int oca_smart_punct_setting_on(const char *value) { return value && !strcmp(value, "on"); }
