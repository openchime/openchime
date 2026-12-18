/* The web widget's pure parts (docs/details/WEB-WIDGET.md): which sites may
 * embed it, a visitor's frames, its tokens and its limits, the hours it is
 * answered in, and the name of a chat's own channel. No I/O; the loop's
 * side is netloop.widget.c, the writer's dbwriter.widget.c. */
#ifndef OCD_WIDGET_H
#define OCD_WIDGET_H
#include "ocd/idtoken.h"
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
 * a WebSocket, {"type":"auth","token":...}; or {"type":"email","email":...},
 * where a reply may be sent. Returns its kind, with the text, the token or the
 * address in *out (heap; NULL for typing), or OCD_WIDGET_BAD. */
enum { OCD_WIDGET_BAD = -1, OCD_WIDGET_MESSAGE = 1, OCD_WIDGET_TYPING = 2, OCD_WIDGET_AUTH = 3, OCD_WIDGET_EMAIL = 4 };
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

/* Whether `s` reads as an email address: one @, something before it and a
 * name with a dot after it, at most 254 bytes, nothing that ends a word. */
int ocd_widget_email_ok(const char *s);

/* Whether the widget is answered at `now_ms`, by OPENCHIME_WIDGET_HOURS:
 * entries such as "Mon-Fri 09:00-17:00" or "Sat 10:00-14:00", separated by
 * commas, in the server's time zone. 1 when it is (always, when `hours` is
 * empty); 0 when not, *next_ms the next opening; -1 when `hours` is not that. */
int ocd_widget_open_at(const char *hours, uint64_t now_ms, uint64_t *next_ms);

/* Who a visitor is (WEB-WIDGET.md §3c), as widget_sessions.known keeps it:
 * nobody said; a name it gave itself, not vouched for or vouched for by the
 * operator's webhook; or the site's signed word. */
enum { OCD_WIDGET_ANON = 0, OCD_WIDGET_UNVERIFIED = 1, OCD_WIDGET_VERIFIED = 2, OCD_WIDGET_SIGNED = 3 };
/* What the team sees beside a name nobody vouched for. */
#define OCD_WIDGET_UNVERIFIED_MARK " (unverified)"
/* A name a visitor gives itself: 1 when it is 1 to OCD_WIDGET_GIVEN_MAX bytes of
 * UTF-8 with no control character, and not blank. */
#define OCD_WIDGET_GIVEN_MAX 64
int ocd_widget_name_ok(const char *s);
/* A site's token for its signed-in visitor, checked against the key set the
 * operator gave (`jwks`), `issuer` and `audience`, as of `now_s`: OCD_IDT_OK
 * with its claims in `out`, or why not. Nothing is fetched. */
int ocd_widget_identify(const char *token, size_t len, const char *jwks, const char *issuer, const char *audience,
                        uint64_t now_s, ocd_idt_claims *out);
/* The visitor a token's subject is, the same each time: "visitor:" and 32 hex
 * digits of SHA-256 over the issuer, a newline and the subject. */
#define OCD_WIDGET_SUBJECT_LEN 40
void ocd_widget_subject(const char *issuer, const char *sub, char out[OCD_WIDGET_SUBJECT_LEN + 1]);
/* What the verification webhook is sent: its length, or -1 when it does not fit. */
int ocd_widget_vouch_body(char *out, size_t cap, uint64_t visitor, const char *name, const char *email, const char *origin);
/* Whether the webhook's answer vouches: {"verified":true}. */
int ocd_widget_vouched(const char *body, size_t len);
/* How long the webhook has to answer. */
#define OCD_WIDGET_VOUCH_MS 5000

#define OCD_WIDGET_NAME_MAX 60     /* a chat's channel's name, with room for a "-2" */
/* OPENCHIME_WIDGET_LANDING: 1 for "channel:<pattern>", *pattern the pattern; 0
 * for "thread"; -1 for anything else. A pattern holds {visitor}, so each
 * chat's channel is its own, and nothing that ends a channel's name. */
int ocd_widget_landing(const char *v, const char **pattern);
/* A chat's channel's name: the pattern with {date} as YYYYMMDD, where the
 * server is, and {visitor} as `visitor`. 0, or -1 when it does not fit. */
int ocd_widget_channel_name(const char *pattern, const char *visitor, uint64_t now_ms, char *out, size_t cap);

#endif
