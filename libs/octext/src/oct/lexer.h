/* A small tokenizer for snippets (REQ-226): enough to colour keywords,
 * strings, comments and numbers in eight languages -- C, Python, JavaScript,
 * shell, JSON, YAML, SQL and Go -- the same in every client. It is not a
 * parser: it reads one pass, left to right, and anything it does not know is
 * plain. An unknown language is all plain.
 *
 * Built into libs/octext/src/oct/richtext.c, beside the rest of the text rendering rules. */
#ifndef OCT_LEXER_H
#define OCT_LEXER_H

#include <stddef.h>
#include <stdint.h>

enum { OCT_LANG_NONE = 0, OCT_LANG_C, OCT_LANG_PYTHON, OCT_LANG_JS, OCT_LANG_SHELL,
       OCT_LANG_JSON, OCT_LANG_YAML, OCT_LANG_SQL, OCT_LANG_GO, OCT_LANG_COUNT };

enum { OCT_LEX_PLAIN = 0, OCT_LEX_KEYWORD, OCT_LEX_STRING, OCT_LEX_COMMENT, OCT_LEX_NUMBER };

/* One coloured span: `len` bytes from `start`. Spans are in order and never
 * overlap; the bytes between them are plain. */
typedef struct { uint32_t start, len; uint8_t kind; } oct_lex_tok;

/* The language a name means -- its own ("c", "python", "javascript", "shell",
 * "json", "yaml", "sql", "go") or a common other ("h", "py", "js", "ts", "sh",
 * "bash", "yml", "golang"), any case -- or OCT_LANG_NONE. */
int oct_lex_language(const char *name);
/* A language's own name, as a snippet stores it ("" for none). */
const char *oct_lex_name(int lang);
/* Its name for people ("C", "Python", ...; "Plain text" for none). */
const char *oct_lex_label(int lang);

/* Colour `n` bytes of `s` in `lang`: up to `cap` spans into `out`, and the
 * count. A full `out` ends the pass: what follows is plain. */
size_t oct_lex(int lang, const char *s, size_t n, oct_lex_tok *out, size_t cap);

#endif
