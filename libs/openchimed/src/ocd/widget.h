/* The web widget's pure parts (docs/details/WEB-WIDGET.md): which sites may
 * embed it, a visitor's frames, its tokens and its limits. No I/O; the loop's
 * side is netloop.widget.c, the writer's dbwriter.widget.c. */
#ifndef OCD_WIDGET_H
#define OCD_WIDGET_H
#include <stddef.h>
#include <stdint.h>

#define OCD_WIDGET_PREFIX        "/widget/v1/"
#define OCD_WIDGET_TEXT_MAX      4000u     /* characters in a visitor's message */
#define OCD_WIDGET_BODY_MAX      16384u    /* a request's body, and a WebSocket frame */
#define OCD_WIDGET_POLL_MS       25000u    /* how long a poll is held with nothing to say */
#define OCD_WIDGET_PER_ADDRESS   30u       /* requests a minute from one address */
#define OCD_WIDGET_PER_VISITOR   10u       /* messages a minute from one visitor */
#define OCD_WIDGET_PER_ORIGIN    600u      /* requests a minute from one site */

/* Whether `origin` (n bytes, as the browser sent it) is one of `list`'s exact
 * origins, separated by spaces or commas. An empty list allows none. */
int ocd_widget_origin_allowed(const char *list, const char *origin, size_t n);

/* A visitor's frame: {"type":"message","text":...} (at most
 * OCD_WIDGET_TEXT_MAX characters, not blank), {"type":"typing"}, or, first on
 * a WebSocket, {"type":"auth","token":...}. Returns its kind, with the text or
 * the token in *out (heap; NULL for typing), or OCD_WIDGET_BAD. */
enum { OCD_WIDGET_BAD = -1, OCD_WIDGET_MESSAGE = 1, OCD_WIDGET_TYPING = 2, OCD_WIDGET_AUTH = 3 };
int ocd_widget_parse_frame(const char *js, size_t n, char **out);

/* A token as the visitor holds it: 64 hex characters, bare or after
 * "Bearer ". 0 with its 32 bytes, else -1. */
int  ocd_widget_token_parse(const char *s, size_t n, uint8_t out[32]);
void ocd_widget_token_hex(const uint8_t tok[32], char out[65]);
/* What a session is found by: the token's SHA-256; the token is never kept. */
void ocd_widget_token_hash(const uint8_t tok[32], uint8_t out[32]);

/* The `after` a poll's path asks for ("...?after=<id>"): 0 and the id (0 when
 * absent), or -1 when it is not a number. */
int ocd_widget_query_after(const char *path, size_t n, uint64_t *after);

/* The route a widget path names: one of these, or OCD_WIDGET_R_NONE. */
enum { OCD_WIDGET_R_NONE = 0, OCD_WIDGET_R_SESSION, OCD_WIDGET_R_SEND, OCD_WIDGET_R_POLL, OCD_WIDGET_R_WS };
int ocd_widget_route(const char *path, size_t n);

#endif
