#ifndef OCA_TRANSCRIPT_H
#define OCA_TRANSCRIPT_H

/* A video message's transcript (VIDEO-MESSAGES.md §10b): lines of
 * "<start ms>\t<text>\n", in time order, as the recording client makes it from
 * the workspace's recognizer and every client reads it back -- under the video
 * as its words, and over it as captions while it plays. */

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t    start_ms;
    const char *text;       /* into the transcript read; not NUL-terminated */
    size_t      len;
} oca_tline;

/* The transcript of `n` segments, each its start and its words (NULL or ""
 * for one with none), into `out`: tabs and newlines in the words become
 * spaces, and whole lines stop before `cap` (and OCW_TRANSCRIPT_MAX). Its
 * length; 0 when nothing was said. */
size_t oca_transcript_build(const uint32_t *start_ms, const char *const *texts, size_t n, char *out, size_t cap);

/* Its lines, up to `max`, those not in the shape skipped. How many. */
size_t oca_transcript_parse(const char *s, size_t len, oca_tline *out, size_t max);

/* The line a caption shows at `ms`: the last to have begun, for as long as
 * the next has not and no longer than OCA_CAPTION_MAX_MS after it began. Its
 * index, or -1. */
#define OCA_CAPTION_MAX_MS 6000u
int oca_transcript_line_at(const oca_tline *lines, size_t n, uint32_t ms);

#endif
