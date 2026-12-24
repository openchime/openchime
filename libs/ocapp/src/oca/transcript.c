/* A video message's transcript (transcript.h). */

#include "oca/transcript.h"
#include "ocw/protocol.h"   /* OCW_TRANSCRIPT_MAX */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

size_t oca_transcript_build(const uint32_t *start_ms, const char *const *texts, size_t n, char *out, size_t cap) {
    size_t o = 0;
    if (!out || !cap) return 0;
    if (cap > OCW_TRANSCRIPT_MAX + 1) cap = OCW_TRANSCRIPT_MAX + 1;
    out[0] = 0;
    for (size_t i = 0; i < n; i++) {
        const char *t = texts ? texts[i] : NULL;
        while (t && (*t == ' ' || *t == '\t' || *t == '\n' || *t == '\r')) t++;
        if (!t || !*t) continue;
        size_t tl = strlen(t);
        while (tl && (t[tl - 1] == ' ' || t[tl - 1] == '\n' || t[tl - 1] == '\r' || t[tl - 1] == '\t')) tl--;
        char head[16];
        int hn = snprintf(head, sizeof head, "%u\t", (unsigned)start_ms[i]);
        if (hn < 0 || o + (size_t)hn + tl + 2 > cap) break;        /* whole lines only */
        memcpy(out + o, head, (size_t)hn);
        o += (size_t)hn;
        for (size_t k = 0; k < tl; k++) {
            char c = t[k];
            out[o++] = (c == '\t' || c == '\n' || c == '\r') ? ' ' : c;
        }
        out[o++] = '\n';
        out[o] = 0;
    }
    return o;
}

size_t oca_transcript_parse(const char *s, size_t len, oca_tline *out, size_t max) {
    size_t n = 0;
    for (const char *p = s, *end = s ? s + len : NULL; p && p < end && n < max;) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        const char *tab = memchr(p, '\t', (size_t)(le - p));
        if (tab && tab > p && le > tab + 1) {
            uint64_t v = 0;
            int ok = 1;
            for (const char *d = p; d < tab; d++) {
                if (*d < '0' || *d > '9' || v > 100000000u) { ok = 0; break; }
                v = v * 10 + (uint64_t)(*d - '0');
            }
            if (ok) { out[n].start_ms = (uint32_t)v; out[n].text = tab + 1; out[n].len = (size_t)(le - tab - 1); n++; }
        }
        p = nl ? nl + 1 : end;
    }
    return n;
}

int oca_transcript_line_at(const oca_tline *lines, size_t n, uint32_t ms) {
    int at = -1;
    for (size_t i = 0; i < n; i++) {
        if (lines[i].start_ms > ms) break;
        at = (int)i;
    }
    if (at < 0 || ms - lines[at].start_ms > OCA_CAPTION_MAX_MS) return -1;
    return at;
}
