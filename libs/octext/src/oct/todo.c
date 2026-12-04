/* To-do lists (oct/todo.h). */

#include "oct/todo.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int oct_todo_blank(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) if (s[i] != ' ' && s[i] != '\t' && s[i] != '\r') return 0;
    return 1;
}

/* [a, b) trimmed of spaces, tabs and a CR. */
static oct_todo_span todo_trim(const char *s, size_t a, size_t b) {
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) b--;
    oct_todo_span sp = { (uint32_t)a, (uint32_t)(b - a) };
    return sp;
}

int oct_todo_parse(const char *body, size_t n, oct_todo_parsed *out) {
    if (!body || !out || n < 5 || memcmp(body, "/todo", 5) != 0) return OCT_TODO_NONE;
    if (n > 5 && body[5] != ' ' && body[5] != '\t' && body[5] != '\n' && body[5] != '\r') return OCT_TODO_NONE;
    memset(out, 0, sizeof *out);
    size_t e = 5;
    while (e < n && body[e] != '\n') e++;
    out->title = todo_trim(body, 5, e);
    if (out->title.len == 0 || out->title.len > OCW_TODO_TITLE_MAX) return OCT_TODO_BAD;
    size_t i = e < n ? e + 1 : n;
    while (i < n) {
        size_t le = i;
        while (le < n && body[le] != '\n') le++;
        oct_todo_span line = todo_trim(body, i, le);
        size_t a = line.off, b = line.off + line.len;
        if (a < b && (body[a] == '-' || body[a] == '*')) { line = todo_trim(body, a + 1, b); a = line.off; }
        if (line.len) {
            if (out->n_tasks == OCW_TODO_MAX_TASKS) return OCT_TODO_BAD;
            size_t colon = a;
            while (colon + 1 < b && !(body[colon] == ':' && body[colon + 1] == ' ')) colon++;
            oct_todo_span nm, ds = { 0, 0 };
            if (colon + 1 < b) { nm = todo_trim(body, a, colon); ds = todo_trim(body, colon + 2, b); }
            else nm = todo_trim(body, a, b);
            if (nm.len == 0 || nm.len > OCW_TODO_NAME_MAX || ds.len > OCW_TODO_DESC_MAX) return OCT_TODO_BAD;
            for (uint16_t k = 0; k < out->n_tasks; k++)
                if (out->name[k].len == nm.len && memcmp(body + out->name[k].off, body + nm.off, nm.len) == 0)
                    return OCT_TODO_DUP;
            out->name[out->n_tasks] = nm;
            out->desc[out->n_tasks] = ds;
            out->n_tasks++;
        }
        i = le + 1;
    }
    return OCT_TODO_OK;
}
