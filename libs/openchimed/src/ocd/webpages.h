/*
 * The daemon's own sign-in pages (AUTH.md §8.10): sign in, sign up with an
 * invitation, change a password. Only the HTML is here -- escaped, self-contained,
 * no external fetches, no cookies, and only the daemon's own small scripts (a
 * show-password toggle, the passkey, the copy button) -- and the headers every
 * page carries; the event loop does the requests and the writer the checks.
 *
 * Every URL a page uses is RELATIVE, so the same pages work whether the browser
 * reached them directly (https://<workspace>/signin) or through a client's
 * loopback tunnel (http://127.0.0.1:<port>/p/<secret>/signin).
 */
#ifndef OCD_WEBPAGES_H
#define OCD_WEBPAGES_H

#include <stddef.h>

typedef enum { OCD_PAGE_SIGNIN, OCD_PAGE_SIGNUP, OCD_PAGE_PASSWORD, OCD_PAGE_DEVICE, OCD_PAGE_STEP,
               OCD_PAGE_SECURITY, OCD_PAGE_RESET } ocd_page_kind;

typedef enum {
    OCD_SEC_SIGNIN = 0,   /* username and password, to begin */
    OCD_SEC_SETUP,        /* the key and QR code, and the first code */
    OCD_SEC_CONFIRM,      /* the first code again, after a wrong one */
    OCD_SEC_CODES,        /* on: the recovery codes, once */
    OCD_SEC_ON,           /* already on: a code turns it off */
    OCD_SEC_OFF,          /* turned off */
    OCD_SEC_PASSKEY,      /* on, the code given: a passkey to add */
    OCD_SEC_PASSKEY_DONE  /* a passkey added */
} ocd_sec_screen;

/* Why a form is back: a stable kind, rendered as the message's
 * data-oc-error="<code>" beside its sentence, so a client or a test reads the
 * outcome from the attribute and never from the words, which may be reworded. */
typedef enum {
    OCD_PERR_NONE = 0,
    OCD_PERR_PW_MISMATCH,        /* the two new passwords differ */
    OCD_PERR_PW_EMPTY,
    OCD_PERR_PW_CHARS,           /* pwpolicy.h's refusals, one each */
    OCD_PERR_PW_SHORT,
    OCD_PERR_PW_LONG,
    OCD_PERR_PW_COMMON,
    OCD_PERR_PW_PERSONAL,
    OCD_PERR_INVITE_INVALID,     /* not an invitation's shape */
    OCD_PERR_SIGNUP_REFUSED,     /* the invitation, or the username taken: never which */
    OCD_PERR_CRED_TOO_LONG,
    OCD_PERR_BAD_CREDENTIALS,    /* username or password: never which */
    OCD_PERR_BAD_CURRENT,        /* username or current password: never which */
    OCD_PERR_RATE_LIMITED,       /* too many attempts from here */
    OCD_PERR_SIGNUP_LIMITED,     /* too many accounts from here */
    OCD_PERR_WORKSPACE_FULL,
    OCD_PERR_STEP_REQUIRED,      /* the workspace requires two-step sign-in */
    OCD_PERR_STEPS_BUSY,         /* too many sign-ins under way */
    OCD_PERR_CODE_WRONG,         /* a second step's code */
    OCD_PERR_CODE_LIMITED,       /* too many wrong codes */
    OCD_PERR_DEVICE_LIMITED,     /* too many device codes tried */
    OCD_PERR_DEVICE_UNKNOWN,     /* a device code not pending */
    OCD_PERR_DEVICE_EXPIRED,
    OCD_PERR_RESET_SPENT,        /* a reset used, or a day old */
    OCD_PERR_NAME_EMPTY,         /* a demo visitor's name (AUTH.md §8.12): none given */
    OCD_PERR_NAME_LONG,
    OCD_PERR_NAME_CHARS,         /* a control character, or not UTF-8 */
    OCD_PERR_NAME_RESERVED,      /* the demo's own, or an owner's or admin's */
    OCD_PERR_INTERNAL,
    OCD_PERR_COUNT
} ocd_page_err;

/* The kind's code ("pw-mismatch", ...), stable; "" for OCD_PERR_NONE. */
const char *ocd_page_err_code(ocd_page_err e);
/* The sentence the form shows for it; "" for OCD_PERR_NONE. */
const char *ocd_page_err_text(ocd_page_err e);
/* pwpolicy.h's refusal as the page's kind. */
ocd_page_err ocd_page_err_pw(int pw_verdict);

/* Every rendered page names itself in <main data-oc-page="<screen>">, and one
 * that reports an outcome adds data-oc-result="<outcome>": the stable markers
 * a client or a test reads a state by. The codes are ocd_page_screen's. */

typedef struct {
    ocd_page_kind kind;
    const char  *redirect_uri;   /* SIGNIN/SIGNUP: where the token goes; "" otherwise */
    const char  *nonce;          /* SIGNIN/SIGNUP: the client's PKCE challenge */
    const char  *username;       /* prefilled, or "" */
    const char  *invite;         /* SIGNUP: the invitation, prefilled, or "" */
    const char  *workspace;      /* SIGNIN/SIGNUP: the workspace's name, or NULL/"" */
    ocd_page_err  err;            /* why the form is back, or OCD_PERR_NONE */
    int          done;           /* PASSWORD: it was changed. DEVICE: approved.
                                  * SIGNIN: a new password was just set */
    /* DEVICE (AUTH.md §8.11): the code, once one is found -- "" asks for it --
     * where the request came from and how long ago, and whether it was denied. */
    const char  *user_code;
    const char  *from;
    unsigned     minutes_ago;
    int          denied;
    /* STEP (AUTH.md §8.6): the ticket the password page earned, and where the
     * code is posted -- relative to the page it answers, which is not always
     * at the same depth. */
    const char  *ticket;
    const char  *action;
    /* SECURITY (AUTH.md §8.6): which of its screens -- and, setting one up, the
     * key to type and the otpauth URI its QR code holds; done, the recovery
     * codes, one per line. */
    ocd_sec_screen sec;
    const char  *secret;
    const char  *otpauth;
    const char  *codes;
    /* RESET (AUTH.md §2): the one-time link's token. */
    const char  *reset;
    /* A passkey (AUTH.md §8.6), offered only on the workspace's own trusted
     * name: 1 to answer with one (STEP), 2 to add one (SECURITY's PASSKEY
     * screen); the ceremony's challenge and relying party, the credentials
     * already there (base64url, comma-separated), and the person's handle and
     * name for a new one. */
    int          pk_mode;
    const char  *pk_challenge, *pk_rp, *pk_creds, *pk_user, *pk_name;
    /* SIGNUP in a demo workspace (AUTH.md §8.12): the one-field form -- the
     * visitor's name, prefilled or "" -- the demo terms' address, and the
     * minutes until the nightly erase at 00:00 UTC. */
    int          demo;
    const char  *name;
    const char  *terms_url;
    unsigned     demo_left_min;
} ocd_page;

/* The page's data-oc-page and data-oc-result values (the latter "" when the
 * page reports no outcome). */
const char *ocd_page_screen(const ocd_page *p);
const char *ocd_page_result(const ocd_page *p);

/* The page, malloc'd, its length in *len. NULL on no memory. */
char *ocd_page_render(const ocd_page *p, size_t *len);
/* The page a mail's link opens (EMAIL.md §8), heap: `confirm`, agreeing to email
 * at `address`, or stopping it; `state` 0 asks, 1 it is done, -1 the link is not
 * one. */
char *ocd_page_mail(int confirm, int state, const char *address, size_t *len);

/* The page for a link that is not a sign-in's (no loopback redirect, no
 * challenge), or for a workspace whose accounts are not local. Static; their
 * <body> carries data-oc-page="invalid" and data-oc-page="unavailable". */
const char *ocd_page_invalid(size_t *len);
const char *ocd_page_unavailable(size_t *len);

/* The same, with what the page needs beyond that, OCD_PAGE_HDR_* or'd: a script
 * the daemon serves (a passkey's, or the recovery codes' copy button:
 * `script-src 'self'`), or a prefetch of the web client from this origin (the
 * demo's sign-up page: `default-src 'self'`, scripts still none). */
enum { OCD_PAGE_HDR_SCRIPTS = 1, OCD_PAGE_HDR_PREFETCH = 2 };
int ocd_page_headers_ex(const char *redirect_uri, int opts, char *out, size_t cap);

/* The passkey script (AUTH.md §8.6), served at /webauthn.js, and its SRI
 * value ("sha256-<base64>") for the page that loads it. */
const char *ocd_webauthn_js(size_t *len);
const char *ocd_webauthn_js_integrity(void);
/* The recovery codes' copy script (AUTH.md §8.6), served at /codes.js, and its
 * SRI value. */
const char *ocd_codes_js(size_t *len);
const char *ocd_codes_js_integrity(void);

/* `in`/`n` with &, <, >, " and ' escaped, appended at `*o` in `out`. -1 if it
 * does not fit. */
int ocd_html_escape(char *out, size_t cap, size_t *o, const char *in, size_t n);

/* The show-password toggle's script, served at /showpw.js, and its SRI value:
 * on the pages with a password field, it reveals a checkbox that shows what
 * was typed. */
const char *ocd_showpw_js(size_t *len);
const char *ocd_showpw_js_integrity(void);

/* Whether a page carries a password field, and so the toggle and its script. */
int ocd_page_has_password(const ocd_page *pp);

#endif /* OCD_WEBPAGES_H */
