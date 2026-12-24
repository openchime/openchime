/*
 * OpenChime client — the view-model + reducers (ARCH-74). See model.h.
 */

#include "ocs/clock.h"
#include "oca/model.h"
#include "oca/releasenotes.h"
#include "oct/richtext.h"
#include "oct/mention.h"   /* oct_keyword_match — the client half of ARCH-103 */
#include "oct/notify.h"
#include "oct/blocks.h"   /* a picker's element types */
#include "oct/searchq.h"   /* a typed in: wins over a search's scope */    /* oct_notify_decide — the one notify rule (ARCH-103) */

#include "ocw/protocol.h"   /* OCW_PRESENCE_OFFLINE */
#include "ocw/scopes.h"     /* a scope in words */
#include <stdarg.h>
#include "ocs/port.h"    /* ocs_localtime_r */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define TYPING_TIMEOUT 6   /* seconds a typing mark stays live without refresh */

void oca_model_init(oca_model *m) {
    memset(m, 0, sizeof *m);
    m->share_receipts = 1;   /* the default, until the daemon says */
    m->recap_time = OCW_RECAP_DEFAULT_TIME;
    m->recap_days = OCW_RECAP_DEFAULT_DAYS;
}

static void msg_clear_unfurls(oca_msg *m) {
    for (uint8_t i = 0; i < m->n_unfurls; i++) {
        free(m->unfurls[i].url); free(m->unfurls[i].title); free(m->unfurls[i].descr);
    }
    free(m->unfurls);
    m->unfurls = NULL;
    m->n_unfurls = m->cap_unfurls = 0;
}

static void msg_free(oca_msg *m) {
    if (m->forward) { free(m->forward->excerpt); free(m->forward->attach_name);
                      free(m->forward); m->forward = NULL; }
    free(m->body); free(m->reactions); free(m->attach);
    free(m->blocks); m->blocks = NULL;
    free(m->poll); m->poll = NULL;
    oca_todo_view_free(m->todo); m->todo = NULL;
    msg_clear_unfurls(m);
}

/* An encrypted DM's texts are wiped, not only freed: once it is forgotten or the
 * app closes, nothing of what was said is left behind (PRIVATE-DM.md). */
static void text_wipe(char *t) {
    if (t) { volatile char *v = t; for (size_t k = 0; v[k]; k++) v[k] = 0; }
}

static void feeds_free(oca_channel *c) {
    for (uint16_t i = 0; i < c->n_feeds; i++) free(c->feeds[i].url);
    free(c->feeds);
    c->feeds = NULL;
    c->n_feeds = 0;
}

static void bookmarks_free(oca_channel *c) {
    for (uint16_t i = 0; i < c->n_bookmarks; i++) free(c->bookmarks[i].address);
    free(c->bookmarks);
    c->bookmarks = NULL;
    c->n_bookmarks = 0;
}

/* Which list a files reply is for: the oldest asked of the channel it is
 * about (a row names its own channel, so a list of every channel takes any).
 * Asks with no reply of their own (refused) are passed over. `end` ends that
 * ask. -1 when none is known: the Files view's, as before. */
static int files_route(oca_model *m, uint64_t ch, int end) {
    while (m->n_freq && m->freq[0].ch != 0 && m->freq[0].ch != ch) {
        memmove(&m->freq[0], &m->freq[1], (m->n_freq - 1) * sizeof m->freq[0]);
        m->n_freq--;
    }
    if (!m->n_freq) return -1;
    int kind = m->freq[0].search;
    if (end) { memmove(&m->freq[0], &m->freq[1], (m->n_freq - 1) * sizeof m->freq[0]); m->n_freq--; }
    return kind;
}

static void channel_free(oca_channel *c) {
    bookmarks_free(c);
    feeds_free(c);
    if (c->e2e) for (size_t i = 0; i < c->n_msgs; i++) text_wipe(c->msgs[i].body);
    for (size_t i = 0; i < c->n_msgs; i++) msg_free(&c->msgs[i]);
    free(c->msgs);
    free(c->name);
    free(c->topic);
    free(c->description);
    free(c->readers);
}

/* Turn a message into a tombstone (REQ-052). The body is not the only thing that
 * goes: reactions, attachments and any pin hung off a body that no longer
 * exists. The daemon drops the same state server-side, so leaving it here left
 * the client showing rows the server had already deleted — a live view that
 * disagreed with what a reload would produce. */
static void msg_tombstone(oca_msg *msg) {
    msg->deleted = 1;
    free(msg->reactions);
    msg->reactions = NULL;
    msg->n_reactions = msg->cap_reactions = 0;
    free(msg->attach);
    msg->attach = NULL;
    msg->n_attach = msg->cap_attach = 0;
    msg_clear_unfurls(msg);
    msg->pinned = 0;
    msg->pinned_by = msg->pinned_at = 0;
    msg->saved = 0;
    msg->saved_at = 0;
    memset(&msg->action, 0, sizeof msg->action);   /* no body, no action (REQ-058) */
    free(msg->poll);   /* nor a question to vote on: the daemon drops it too (REQ-225) */
    msg->poll = NULL;
    free(msg->blocks);   /* nor an app's blocks */
    msg->blocks = NULL;
    oca_todo_view_free(msg->todo);   /* nor a list: a restore sends it back */
    msg->todo = NULL;
}

/* Fold one TODO frame's range into a message's list. The range from 0 starts
 * the list afresh -- every task's slot, the title and author -- so a list is
 * always exactly what the daemon last sent, never a mix. */
static void msg_set_todo(oca_msg *msg, const oca_ev *e) {
    const oca_todo_view *v = e->todo;
    if (msg->deleted || !v) return;
    if (e->todo_first == 0 || !msg->todo || msg->todo->total != v->total) {
        oca_todo_view *n = calloc(1, sizeof *n);
        if (!n) return;
        n->tasks = calloc(v->total ? v->total : 1, sizeof *n->tasks);
        if (!n->tasks) { free(n); return; }
        n->cap = v->total;
        n->total = v->total;
        oca_todo_view_free(msg->todo);
        msg->todo = n;
    }
    oca_todo_view *t = msg->todo;
    t->author_id = v->author_id;
    free(t->title);
    t->title = strdup(v->title ? v->title : "");
    for (uint8_t i = 0; i < e->todo_n; i++) {
        uint32_t at = (uint32_t)e->todo_first + i;
        if (at >= t->cap) break;
        free(t->tasks[at].name); free(t->tasks[at].desc);
        t->tasks[at] = v->tasks[i];
        t->tasks[at].name = strdup(v->tasks[i].name ? v->tasks[i].name : "");
        t->tasks[at].desc = strdup(v->tasks[i].desc ? v->tasks[i].desc : "");
    }
}

/* Set a message's action from what the daemon sent (REQ-058, ARCH-115): an
 * ACTION frame, or the one the net thread paired with a live message. An event
 * that carries no answer leaves the message as it was. The span is checked
 * against the body the model holds, so a frame that disagreed with it can only
 * clear an action, never point outside the text. */
static void msg_set_action(oca_msg *msg, const oca_ev *e) {
    if (!e->action_known) return;
    memset(&msg->action, 0, sizeof msg->action);
    if (!e->action || msg->deleted || !msg->body) return;
    size_t blen = strlen(msg->body);
    if (e->action_len == 0 || e->action_start > blen || e->action_len > blen - e->action_start) return;
    msg->action.present = 1;
    msg->action.start   = e->action_start;
    msg->action.len     = e->action_len;
    snprintf(msg->action.actor_name, sizeof msg->action.actor_name, "%s", e->actor_name);
}

/* A tombstone that was taken back (REQ-052): the body again. Whatever the
 * tombstone dropped -- files, reactions -- is told again separately. */
static void msg_untombstone(oca_msg *msg, const char *body) {
    if (!msg->deleted) return;
    msg->deleted = 0;
    free(msg->body);
    msg->body = body ? strdup(body) : NULL;
}

/* Apply a PIN event to one message, wherever it lives (REQ-230). */
/* Both message lists, always — the channel's and any open thread's. Keeping this
 * beside msg_set_pinned because it is the same shape and the same trap: applying
 * a pin to only c->msgs left a pinned REPLY looking unpinned in the thread pane. */
static void msg_set_saved(oca_msg *msg, const oca_ev *e) {
    msg->saved    = (e->op == 1);
    msg->saved_at = (e->op == 1) ? e->pinned_at : 0;   /* the ev's timestamp slot */
    msg->remind_at = (e->op == 1) ? e->remind_at : 0;  /* REQ-283 */
}

static void msg_set_pinned(oca_msg *msg, const oca_ev *e) {
    msg->pinned    = (e->op == 1);
    msg->pinned_by = (e->op == 1) ? e->user_id : 0;
    msg->pinned_at = (e->op == 1) ? e->server_time : 0;
}

/* Fold a reaction aggregate (emoji now has `count` reactors) into a message. */
static void msg_apply_reaction(oca_msg *msg, const char *emoji, uint32_t count,
                               uint8_t op, int is_me) {
    if (!emoji || !emoji[0]) return;
    uint8_t idx = msg->n_reactions;
    for (uint8_t i = 0; i < msg->n_reactions; i++)
        if (strcmp(msg->reactions[i].emoji, emoji) == 0) { idx = i; break; }

    if (count == 0) {                         /* emoji fully removed: drop the row */
        if (idx < msg->n_reactions) {
            msg->reactions[idx] = msg->reactions[msg->n_reactions - 1];
            msg->n_reactions--;
        }
        return;
    }
    if (idx == msg->n_reactions) {            /* new emoji: append (grow if needed) */
        if (msg->n_reactions == msg->cap_reactions) {
            uint8_t cap = msg->cap_reactions ? (uint8_t)(msg->cap_reactions * 2) : 4;
            oca_reaction *nr = realloc(msg->reactions, (size_t)cap * sizeof *nr);
            if (!nr) return;
            msg->reactions = nr; msg->cap_reactions = cap;
        }
        oca_reaction *r = &msg->reactions[idx];
        memset(r, 0, sizeof *r);
        snprintf(r->emoji, sizeof r->emoji, "%s", emoji);
        msg->n_reactions++;
    }
    msg->reactions[idx].count = count;
    if (is_me) msg->reactions[idx].mine = (op == 1 /* OCW_REACT_ADD */) ? 1 : 0;
}

/* The core's clocks are the one clock (libs/ocsys/src/ocs/clock.h), so a frontend, the
 * net thread and a test holding it all read the same time. */
static time_t model_time(void) { return ocs_clock_wall_s(); }

uint64_t oca_model_now_ms(void) { return ocs_clock_mono_ms(); }

uint64_t oca_model_reconnect_in(const oca_model *m, uint64_t now_ms) {
    if (!m || !m->reconnect_at_ms || m->reconnect_at_ms <= now_ms) return 0;
    return m->reconnect_at_ms - now_ms;
}

int oca_model_user_is_agent(const oca_model *m, uint64_t user_id) {
    for (size_t i = 0; m && i < m->n_users; i++)
        if (m->users[i].user_id == user_id) return m->users[i].agent != 0;
    return 0;
}

const oca_ephemeral *oca_model_ephemeral(const oca_model *m, uint64_t channel_id) {
    for (size_t i = m ? m->n_ephemerals : 0; i-- > 0;)
        if (m->ephemerals[i].channel_id == channel_id) return &m->ephemerals[i];
    return NULL;
}

void oca_model_ephemeral_dismiss(oca_model *m, uint64_t id) {
    for (size_t i = 0; m && i < m->n_ephemerals; i++)
        if (m->ephemerals[i].id == id) {
            free(m->ephemerals[i].body);
            free(m->ephemerals[i].blocks);
            memmove(&m->ephemerals[i], &m->ephemerals[i + 1], (m->n_ephemerals - i - 1) * sizeof m->ephemerals[0]);
            m->n_ephemerals--;
            return;
        }
}

int oca_model_user_is_bot(const oca_model *m, uint64_t user_id) {
    for (size_t i = 0; m && i < m->n_users; i++)
        if (m->users[i].user_id == user_id) return m->users[i].bot != 0;
    return 0;
}

int oca_model_take_outwh_secret(oca_model *m, char *out, size_t cap, uint64_t *webhook_id) {
    if (!m || !m->outwh_secret[0]) return 0;
    if (out && cap) snprintf(out, cap, "%s", m->outwh_secret);
    if (webhook_id) *webhook_id = m->outwh_secret_id;
    for (volatile char *z = m->outwh_secret; z < m->outwh_secret + sizeof m->outwh_secret; z++) *z = 0;
    m->outwh_secret_id = 0;
    return 1;
}

int oca_model_take_app_secrets(oca_model *m, char *bot, char *app_level, char *signing, char *client, size_t cap,
                               uint64_t *install_id) {
    if (!m || !m->app_secrets_install) return 0;
    if (bot && cap) snprintf(bot, cap, "%s", m->app_bot_token);
    if (app_level && cap) snprintf(app_level, cap, "%s", m->app_level_token);
    if (signing && cap) snprintf(signing, cap, "%s", m->app_signing_secret);
    if (client && cap) snprintf(client, cap, "%s", m->app_client_secret);
    if (install_id) *install_id = m->app_secrets_install;
    for (volatile char *z = m->app_bot_token; z < m->app_bot_token + sizeof m->app_bot_token; z++) *z = 0;
    for (volatile char *z = m->app_level_token; z < m->app_level_token + sizeof m->app_level_token; z++) *z = 0;
    for (volatile char *z = m->app_signing_secret; z < m->app_signing_secret + sizeof m->app_signing_secret; z++) *z = 0;
    for (volatile char *z = m->app_client_secret; z < m->app_client_secret + sizeof m->app_client_secret; z++) *z = 0;
    m->app_secrets_install = 0;
    return 1;
}

int oca_model_take_app_options(oca_model *m, uint32_t req, char **json, char *why, size_t cap) {
    if (!m || !req || m->app_options_req != req) return 0;
    if (json) *json = m->app_options; else free(m->app_options);
    if (why && cap) snprintf(why, cap, "%s", m->app_options_err);
    m->app_options = NULL;
    m->app_options_err[0] = '\0';
    m->app_options_req = 0;
    return 1;
}

int oca_model_take_app_hook(oca_model *m, char *url, size_t cap, uint64_t *install_id) {
    if (!m || !m->app_hook_install) return 0;
    if (url && cap) snprintf(url, cap, "%s", m->app_hook_url);
    if (install_id) *install_id = m->app_hook_install;
    for (volatile char *z = m->app_hook_url; z < m->app_hook_url + sizeof m->app_hook_url; z++) *z = 0;
    m->app_hook_install = 0;
    return 1;
}

void oca_model_clear_app_code(oca_model *m) {
    if (!m) return;
    memset(&m->app_code_app, 0, sizeof m->app_code_app);
    m->app_code[0] = m->app_code_redirect[0] = '\0';
    m->app_code_have = m->app_code_as_me = 0;
}

int oca_model_take_app_refusal(oca_model *m, char *out, size_t cap) {
    if (!m || !m->app_refusal[0]) return 0;
    if (out && cap) snprintf(out, cap, "%s", m->app_refusal);
    m->app_refusal[0] = '\0';
    return 1;
}

/* A line into `out` at `*at`, cut where it would not fit. */
static void words_line(char *out, size_t cap, size_t *at, const char *fmt, ...) {
    if (*at >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(out + *at, cap - *at, fmt, ap);
    va_end(ap);
    if (k < 0) return;
    *at += (size_t)k < cap - *at ? (size_t)k : cap - *at - 1;
}

int oca_app_describe(const char *js, size_t len, char *out, size_t cap) {
    if (!out || !cap) return -1;
    out[0] = '\0';
    ocw_manifest mf;
    char err[OCW_MANIFEST_ERR_MAX];
    if (!js || ocw_manifest_parse(js, len, &mf, err, sizeof err) != 0) {
        snprintf(out, cap, "Not an app's manifest: %s", js ? err : "none was sent");
        return -1;
    }
    size_t at = 0;
    int inws = mf.type == OCW_APP_IN_WORKSPACE;
    words_line(out, cap, &at, "%s %s, %s, by %s.\n", mf.name, mf.version,
               inws ? "an app that runs inside this workspace"
                    : mf.delivery == OCW_DELIVERY_SOCKET ? "an app that runs elsewhere and connects here"
                                                          : "an app that runs elsewhere, sent events over HTTPS",
               mf.dev_name);
    words_line(out, cap, &at, "%s\n", mf.description);
    if (mf.scopes && *mf.scopes) {
        words_line(out, cap, &at, "It may:\n");
        for (const char *s = mf.scopes; *s; ) {
            const char *e = strchr(s, ' ');
            size_t n = e ? (size_t)(e - s) : strlen(s);
            const ocw_scope *sc = ocw_scope_find(s, n);
            words_line(out, cap, &at, "  - %s (%.*s)\n", sc ? sc->desc : "", (int)n, s);
            s += n;
            while (*s == ' ') s++;
        }
    } else words_line(out, cap, &at, "It asks for no access.\n");
    for (int i = 0; i < mf.n_hosts; i++) words_line(out, cap, &at, "%s%s\n", i ? "  - " : "It reaches these addresses on the internet:\n  - ", mf.hosts[i]);
    for (int i = 0; i < mf.n_secrets; i++)
        words_line(out, cap, &at, "%s%s: %s\n", i ? "  - " : "It keeps these secrets, which you enter:\n  - ", mf.secrets[i].name, mf.secrets[i].description);
    for (int i = 0; i < mf.n_providers; i++)
        words_line(out, cap, &at, "%sto %s for a person who connects it\n", i ? "  - " : "It signs in elsewhere:\n  - ", mf.providers[i].name);
    if (mf.inbound_webhook) words_line(out, cap, &at, "It takes requests at an address of its own.\n");
    for (int i = 0; i < mf.n_commands; i++)
        words_line(out, cap, &at, "%s/%s: %s\n", i ? "  - " : "Its commands:\n  - ", mf.commands[i].name, mf.commands[i].description);
    for (int i = 0; i < mf.n_shortcuts; i++)
        words_line(out, cap, &at, "%s%s (%s): %s\n", i ? "  - " : "Its shortcuts:\n  - ", mf.shortcuts[i].name,
                   mf.shortcuts[i].message ? "on a message" : "from the composer", mf.shortcuts[i].description);
    if (mf.n_events) {
        words_line(out, cap, &at, "It is told of:");
        for (int i = 0; i < mf.n_events; i++) words_line(out, cap, &at, "%s %s", i ? "," : "", mf.events[i]);
        words_line(out, cap, &at, "\n");
    }
    for (int i = 0; i < mf.n_schedules; i++) {
        if (mf.schedules[i].cron) words_line(out, cap, &at, "%s%s, at %s\n", i ? "  - " : "It runs on its own:\n  - ", mf.schedules[i].name, mf.schedules[i].cron);
        else words_line(out, cap, &at, "%s%s, every %u minutes\n", i ? "  - " : "It runs on its own:\n  - ", mf.schedules[i].name,
                        (unsigned)(mf.schedules[i].every_s / 60));
    }
    while (at > 0 && out[at - 1] == '\n') out[--at] = '\0';
    ocw_manifest_free(&mf);
    return inws;
}

int oca_model_take_release_notes(oca_model *m, void *out) {
    if (!m || !m->rn_ready || !out) return -1;
    const char *b = m->rn_body ? m->rn_body : "";
    int rc = oca_releasenotes_read(m->rn_status, b, strlen(b), (oca_releasenotes *)out);
    free(m->rn_body);
    m->rn_body = NULL;
    m->rn_ready = 0;
    return rc;
}

int oca_model_take_agent_token(oca_model *m, char *out, size_t cap, uint64_t *agent_id, uint64_t *token_id,
                              char *scopes, size_t scopes_cap) {
    if (!m || !m->agent_token[0]) return 0;
    if (out && cap) snprintf(out, cap, "%s", m->agent_token);
    if (scopes && scopes_cap) snprintf(scopes, scopes_cap, "%s", m->agent_token_scopes);
    if (agent_id) *agent_id = m->agent_token_agent;
    if (token_id) *token_id = m->agent_token_id;
    for (volatile char *z = m->agent_token; z < m->agent_token + sizeof m->agent_token; z++) *z = 0;
    m->agent_token_scopes[0] = '\0';
    m->agent_token_agent = m->agent_token_id = 0;
    return 1;
}

uint8_t *oca_model_take_attachment(oca_model *m, uint64_t *attachment_id, size_t *len) {
    return oca_model_take_image(m, attachment_id, len, NULL);
}

uint8_t *oca_model_take_image(oca_model *m, uint64_t *attachment_id, size_t *len, uint8_t *rung) {
    if (!m || !m->n_fetched) return NULL;
    uint8_t *d = m->fetched[0].data;
    if (attachment_id) *attachment_id = m->fetched[0].id;
    if (len) *len = m->fetched[0].len;
    if (rung) *rung = m->fetched[0].rung;
    memmove(m->fetched, m->fetched + 1, (m->n_fetched - 1) * sizeof m->fetched[0]);
    m->n_fetched--;
    return d;
}

int oca_model_take_missing(oca_model *m, uint64_t *id, uint8_t *rung) {
    if (!m || !m->n_missing) return 0;
    *id = m->missing[0].id;
    *rung = m->missing[0].rung;
    memmove(m->missing, m->missing + 1, --m->n_missing * sizeof m->missing[0]);
    return 1;
}
uint32_t oca_model_pdf_pages(const oca_model *m, uint64_t attachment_id) { return m && m->pdf_id == attachment_id ? m->pdf_pages : 0; }

void oca_model_format_duration(uint32_t ms, char *out, size_t cap) {
    uint32_t s = (ms + 500) / 1000;
    if (s >= 3600) snprintf(out, cap, "%u:%02u:%02u", s / 3600, (s / 60) % 60, s % 60);
    else           snprintf(out, cap, "%u:%02u", s / 60, s % 60);
}

void oca_model_set_clock12(oca_model *m, int on) { if (m) m->clock12 = on ? 1 : 0; }

/* This device's offset from UTC at `at_ms`, in minutes: the local calendar
 * time the C library gives for that moment, less the moment. Asked per moment,
 * so a time across a daylight-saving change reads as it will be then. */
static int local_offset_min(int64_t at_ms) {
    time_t t = (time_t)(at_ms / 1000);
    struct tm lt;
    if (!ocs_localtime_r(&t, &lt)) return 0;
    int64_t y = lt.tm_year + 1900, mo = lt.tm_mon + 1, d = lt.tm_mday;
    y -= mo <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
    int64_t doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t days = era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
    int64_t local = days * 86400 + lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec;
    return (int)((local - (int64_t)t) / 60);
}

void oca_model_clock(const oca_model *m, int64_t at_ms, oct_rt_clock *out) {
    if (!out) return;
    out->tz_min = local_offset_min(at_ms);
    out->time24 = !(m && m->clock12);
    out->utc = 0;
    out->now_ms = (int64_t)model_time() * 1000;
    out->tz_at = local_offset_min;           /* each time in a line at its own offset */
}

size_t oca_model_time_text(const oca_model *m, int64_t at_ms, int form, char *out, size_t cap) {
    oct_rt_clock k;
    oca_model_clock(m, at_ms, &k);
    return oct_rt_time_text(at_ms, &k, form, out, cap);
}

/* A body as an excerpt shows it: each table one line saying what it is
 * (MARKDOWN.md §1a), so a sidebar row or a toast never reads as pipes, each
 * time token its time in this reader's zone (§1c), and each spoiler
 * "[spoiler]" (§1d), so no excerpt gives away what it hides. Each token at the
 * device's offset on its own date (the clock's tz_at): this is also a
 * message's spoken name, which must not read a summer time an hour out. */
static void preview_set(const oca_model *m, char *out, size_t cap, const char *text) {
    if (!out || !cap) return;
    if (!text) { out[0] = '\0'; return; }
    if (!strchr(text, '|') && !strstr(text, "<time:") && !strstr(text, "```spoiler") && !strstr(text, ">!")) { snprintf(out, cap, "%s", text); return; }
    oct_rt_clock k;
    oca_model_clock(m, (int64_t)model_time() * 1000, &k);
    oct_rt_flatten_at(text, strlen(text), &k, out, cap);
}

void oca_model_line(const oca_model *m, uint64_t author_id, const char *name, int action,
                   const char *text, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0';
    if (!text) text = "";
    if (!action) { preview_set(m, out, cap, text); return; }
    const char *who = (name && name[0]) ? name : oca_model_user_name(m, author_id);
    int n = snprintf(out, cap, "%s ", who ? who : "");
    if (n > 0 && (size_t)n < cap) preview_set(m, out + n, cap - (size_t)n, text);
}

void oca_model_msg_preview(const oca_model *m, const oca_msg *msg, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0';
    if (!msg) return;
    if (msg->action.present && msg->body) {
        oca_model_line(m, msg->author_id,
                      msg->action.actor_name[0] ? msg->action.actor_name : msg->author_name,
                      1, msg->body + msg->action.start, out, cap);
        return;
    }
    if (msg->body && msg->body[0]) { preview_set(m, out, cap, msg->body); return; }
    if (!msg->n_attach) return;
    const oca_attachment *a = &msg->attach[0];
    if (a->media_kind == OCW_MEDIA_VIDEO_MESSAGE) {
        char d[16];
        oca_model_format_duration(a->duration_ms, d, sizeof d);
        snprintf(out, cap, "\xF0\x9F\x8E\xA5 Video message (%s)", d);
    } else if (a->media_kind == OCW_MEDIA_AUDIO_CLIP) {
        char d[16];
        oca_model_format_duration(a->duration_ms, d, sizeof d);
        snprintf(out, cap, "\xF0\x9F\x8E\x99 Audio clip (%s)", d);
    } else {
        snprintf(out, cap, "\xF0\x9F\x93\x8E %s", a->filename);
    }
}

oca_pdm_view *oca_model_pdm(oca_model *m, uint64_t id) {
    for (size_t i = 0; id && i < m->n_pdms; i++) if (m->pdms[i].id == id) return &m->pdms[i];
    return NULL;
}

void oca_model_pdm_forget(oca_model *m, uint64_t id) {
    oca_channel *c = oca_model_channel(m, id);
    if (c && c->e2e) {   /* what was said goes, wiped; the row goes from the sidebar */
        for (size_t i = 0; i < c->n_msgs; i++) { text_wipe(c->msgs[i].body); msg_free(&c->msgs[i]); }
        free(c->msgs);
        c->msgs = NULL;
        c->n_msgs = c->cap_msgs = 0;
        c->preview[0] = '\0';
        c->unread = 0;
        c->forgotten = 1;
        c->info_seq++;
    }
    for (size_t i = 0; id && i < m->n_pdms; i++)
        if (m->pdms[i].id == id) {
            memset(&m->pdms[i], 0, sizeof m->pdms[0]);
            memmove(&m->pdms[i], &m->pdms[i + 1], (m->n_pdms - i - 1) * sizeof m->pdms[0]);
            m->n_pdms--;
            memset(&m->pdms[m->n_pdms], 0, sizeof m->pdms[0]);
            m->pdm_seq++;
            return;
        }
}

int oca_model_recap_has(const oca_model *m, uint64_t channel_id) {
    for (uint8_t i = 0; m && i < m->recap_n; i++) if (m->recap_ch[i] == channel_id) return 1;
    return 0;
}

int oca_channel_prefixes_parse(const char *s, oca_channel_prefix *out, int max) {
    int n = 0;
    if (max > OCA_CHANNEL_PREFIX_MAX) max = OCA_CHANNEL_PREFIX_MAX;
    while (s && *s && n < max) {
        const char *end = strchr(s, ',');
        size_t len = end ? (size_t)(end - s) : strlen(s);
        const char *colon = memchr(s, ':', len);
        size_t plen = colon ? (size_t)(colon - s) : len;
        while (plen && s[0] == ' ') { s++; plen--; len--; }
        if (plen && plen <= 20) {
            snprintf(out[n].prefix, sizeof out[n].prefix, "%.*s", (int)plen, s);
            if (colon) snprintf(out[n].desc, sizeof out[n].desc, "%.*s", (int)(len - plen - 1), colon + 1);
            else out[n].desc[0] = '\0';
            n++;
        }
        s = end ? end + 1 : NULL;
    }
    return n;
}

int oca_model_workspace_setting(const oca_model *m, const char *key, char *out, size_t cap) {
    if (out && cap) out[0] = '\0';
    if (!m || !key || !m->ws_settings) return 0;
    size_t kl = strlen(key);
    for (const char *p = m->ws_settings; *p; ) {
        const char *end = strchr(p, '\x1e');
        if (!end) end = p + strlen(p);
        const char *sep = memchr(p, '\x1f', (size_t)(end - p));
        if (sep && (size_t)(sep - p) == kl && memcmp(p, key, kl) == 0) {
            if (out && cap) snprintf(out, cap, "%.*s", (int)(end - sep - 1), sep + 1);
            return 1;
        }
        p = *end ? end + 1 : end;
    }
    return 0;
}

int oca_model_may_add_emoji(const oca_model *m) {
    char who[16];
    if (!m || !oca_model_workspace_setting(m, "custom_emoji_add", who, sizeof who) || strcmp(who, "admins") != 0)
        return 1;
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == m->user_id) return m->users[i].role >= OCW_ROLE_ADMIN;
    return 0;
}

int oca_model_may_change_own(const oca_model *m, uint64_t sent_ms, int edit, uint64_t now_ms) {
    char v[24];
    if (!oca_model_workspace_setting(m, edit ? "edit_window" : "delete_window", v, sizeof v) || !v[0]) return 1;
    if (!strcmp(v, "never")) return 0;
    uint64_t win = strtoull(v, NULL, 10) * 1000u;
    return now_ms <= sent_ms || now_ms - sent_ms <= win;
}

int oca_model_broadcast_will_notify(const oca_model *m, uint64_t channel_id, const char *body,
                                   char *token, size_t tcap, size_t *members) {
    if (token && tcap) token[0] = '\0';
    if (members) *members = 0;
    if (!m || !body) return -1;
    oct_mention mm[OCT_MENTION_MAX];
    size_t n = oct_mention_scan(body, strlen(body), mm, OCT_MENTION_MAX), i;
    if (n > OCT_MENTION_MAX) n = OCT_MENTION_MAX;
    for (i = 0; i < n; i++)
        if (mm[i].kind == OCT_MENTION_HERE || mm[i].kind == OCT_MENTION_CHANNEL || mm[i].kind == OCT_MENTION_EVERYONE) break;
    if (i == n) return -1;
    if (token && tcap) snprintf(token, tcap, "@%s", mm[i].name);
    /* An encrypted DM's body is ciphertext to the daemon (PRIVATE-DM.md): it
     * stores no mention row for it, so a broadcast there notifies nobody,
     * whoever writes it and whatever the conversation's size -- and its member
     * list is not needed to say so. */
    const oca_channel *ch = oca_model_channel((oca_model *)m, channel_id);
    if (ch && ch->e2e) return 0;
    char who[16] = "", lg[16] = "";
    oca_model_workspace_setting(m, "broadcast_mentions", who, sizeof who);
    oca_model_workspace_setting(m, "broadcast_large", lg, sizeof lg);
    long large = strtol(lg, NULL, 10);
    if (large < 0) large = 0;
    uint8_t role = OCW_ROLE_MEMBER;
    for (size_t k = 0; k < m->n_users; k++)
        if (m->users[k].user_id == m->user_id) { role = m->users[k].role; break; }
    int allowed = strcmp(who, "nobody") != 0 && !(!strcmp(who, "admins") && role < OCW_ROLE_ADMIN);
    /* The channel's size is what only its own loaded member list says: one
     * still loading, or another channel's (a call's, say), is not it. At the
     * cap the list stops counting and the channel may be far larger, so no
     * number is given and the composer says "everyone here". */
    int known = m->chanmem_channel == channel_id && !m->chanmem_loading;
    if (members && known && m->n_chanmem < OCW_MAX_MEMBER_LIST) *members = m->n_chanmem;
    /* No threshold: every channel is large, whatever its size, and there is
     * nothing to confirm. */
    if (large == 0) return allowed;
    /* Otherwise the answer is the size, and a guess either way tells someone
     * their message will not notify when it will, or asks them to confirm in
     * a small channel. The list is the daemon's count up to its cap, and the
     * threshold is at most the cap, so the two agree on which side of it the
     * channel is. */
    if (!known) return 3;
    if (m->n_chanmem < (size_t)large) return 1;
    return allowed ? 2 : 0;
}

void oca_model_broadcast_whom(size_t members, char *out, size_t cap) {
    if (!out || !cap) return;
    if (members) snprintf(out, cap, "%zu people", members);
    else snprintf(out, cap, "everyone here");
}

void oca_model_broadcast_check(const oca_model *m, uint64_t channel_id, const char *body,
                              oca_bc_check *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    size_t n = 0;
    int bc = oca_model_broadcast_will_notify(m, channel_id, body, out->token, sizeof out->token, &n);
    /* Said of the conversation it is: an encrypted DM's note says why nobody
     * is notified, and a DM or a group DM is a conversation, not a channel. */
    const oca_channel *c = m ? oca_model_channel((oca_model *)m, channel_id) : NULL;
    switch (bc) {
    case 0:
        out->act = OCA_BC_NOTE;
        if (c && c->e2e)
            snprintf(out->note, sizeof out->note, "%s won't notify anyone: this conversation is encrypted.", out->token);
        else
            snprintf(out->note, sizeof out->note, "%s won't notify anyone here.", out->token);
        break;
    case 2:
        out->act = OCA_BC_CONFIRM;
        oca_model_broadcast_whom(n, out->whom, sizeof out->whom);
        snprintf(out->title, sizeof out->title, "Notify %s?", out->whom);
        snprintf(out->why, sizeof out->why, "%s notifies everyone in this %s.", out->token,
                 c && c->kind == OCW_CHANNEL_KIND_DM ? "conversation" : "channel");
        break;
    case 3:
        out->act = OCA_BC_LOAD;
        snprintf(out->note, sizeof out->note, "Checking how many people %s reaches\u2026", out->token);
        break;
    default:
        out->act = OCA_BC_SEND;
        break;
    }
}

int oca_model_has_default_quiet_hours(const oca_model *m) {
    char v[40];
    return oca_model_workspace_setting(m, "default_quiet_hours", v, sizeof v) && v[0];
}

int oca_model_connections_on(const oca_model *m) {
    char v[8];
    return !oca_model_workspace_setting(m, "mcp_connections", v, sizeof v) || strcmp(v, "off") != 0;
}

int oca_model_receipts_on(const oca_model *m) {
    char v[8];
    return !oca_model_workspace_setting(m, "read_receipts", v, sizeof v) || strcmp(v, "off") != 0;
}

static void lks_free(oca_model *m) {
    for (uint16_t i = 0; i < m->n_lks; i++) { oct_re_free(m->lk_compiled[i].re); m->lk_compiled[i].re = NULL; }
    m->n_lks = 0;
}

void oca_model_use_linkifiers(const oca_model *m) {
    if (m) oct_rt_linkifiers_set(m->lk_compiled, m->n_lks);
    else oct_rt_linkifiers_set(NULL, 0);
}

int oca_model_file_starred(const oca_model *m, uint64_t attachment_id) {
    for (uint16_t i = 0; m && i < m->n_starred; i++) if (m->starred[i] == attachment_id) return 1;
    return 0;
}

static void appview_clear(oca_appview *v) { free(v->json); free(v->errors); memset(v, 0, sizeof *v); }

static void appview_fill(oca_appview *v, const oca_ev *e) {
    appview_clear(v);
    v->id = e->message_id;
    v->install = e->app_install;
    v->bot = e->app_bot;
    snprintf(v->app_name, sizeof v->app_name, "%s", e->body ? e->body : "");
    v->json = strdup(e->blocks ? e->blocks : "");
}

/* A view, as the daemon says: a modal opened (the only one), pushed onto its
 * stack, updated where it is, closed with any pushed on it, all cleared,
 * answered with errors; or a Home tab. */
static void apply_app_view(oca_model *m, oca_ev *e) {
    m->views_seq++;
    switch (e->app_op) {
    case OCW_APP_VIEW_OPEN:
        for (size_t i = 0; i < m->n_modals; i++) appview_clear(&m->modals[i]);
        m->n_modals = 0;
        appview_fill(&m->modals[m->n_modals++], e);
        break;
    case OCW_APP_VIEW_PUSH:
        if (m->n_modals == OCA_MODALS_MAX) {   /* the daemon holds three: never more here */
            appview_clear(&m->modals[0]);
            memmove(&m->modals[0], &m->modals[1], (OCA_MODALS_MAX - 1) * sizeof m->modals[0]);
            memset(&m->modals[OCA_MODALS_MAX - 1], 0, sizeof m->modals[0]);
            m->n_modals--;
        }
        appview_fill(&m->modals[m->n_modals++], e);
        break;
    case OCW_APP_VIEW_UPDATE:
        for (size_t i = 0; i < m->n_modals; i++)
            if (m->modals[i].id == e->message_id) appview_fill(&m->modals[i], e);
        break;
    case OCW_APP_VIEW_CLOSE:
        for (size_t i = 0; i < m->n_modals; i++)
            if (m->modals[i].id == e->message_id) {
                for (size_t k = i; k < m->n_modals; k++) appview_clear(&m->modals[k]);
                m->n_modals = i;
                break;
            }
        break;
    case OCW_APP_VIEW_CLEAR:
        for (size_t i = 0; i < m->n_modals; i++) appview_clear(&m->modals[i]);
        m->n_modals = 0;
        break;
    case OCW_APP_VIEW_ERRORS:
        for (size_t i = 0; i < m->n_modals; i++)
            if (m->modals[i].id == e->message_id || (!e->message_id && i + 1 == m->n_modals)) {
                free(m->modals[i].errors);
                m->modals[i].errors = e->app_errors;
                e->app_errors = NULL;
                break;
            }
        for (size_t i = 0; e->app_errors && i < m->n_homes; i++)
            if (m->homes[i].id == e->message_id) {
                free(m->homes[i].errors);
                m->homes[i].errors = e->app_errors;
                e->app_errors = NULL;
            }
        break;
    case OCW_APP_VIEW_HOME: {
        if (!e->app_bot) break;
        size_t k = 0;
        while (k < m->n_homes && m->homes[k].bot != e->app_bot) k++;
        if (k == m->n_homes) {
            if (m->n_homes == OCA_HOMES_MAX) {
                appview_clear(&m->homes[0]);
                memmove(&m->homes[0], &m->homes[1], (OCA_HOMES_MAX - 1) * sizeof m->homes[0]);
                memset(&m->homes[OCA_HOMES_MAX - 1], 0, sizeof m->homes[0]);
                m->n_homes--;
            }
            k = m->n_homes++;
        }
        appview_fill(&m->homes[k], e);
        break;
    }
    default:
        break;
    }
}

const oca_appview *oca_model_modal(const oca_model *m) { return m && m->n_modals ? &m->modals[m->n_modals - 1] : NULL; }

const oca_appview *oca_model_home(const oca_model *m, uint64_t bot) {
    for (size_t i = 0; m && i < m->n_homes; i++)
        if (m->homes[i].bot == bot) return &m->homes[i];
    return NULL;
}

int oca_views_value_add(char **acc, unsigned block, int el, const char *value) {
    size_t have = *acc ? strlen(*acc) : 0, add = (value ? strlen(value) : 0) + 32;
    char *g = realloc(*acc, have + add);
    if (!g) return -1;
    snprintf(g + have, add, "%s%u\x1f%d\x1f%s", have ? "\x1e" : "", block, el, value ? value : "");
    *acc = g;
    return 0;
}

static int pick_one(const oca_model *m, int el_type, const char *nm, char *id, size_t cap) {
    if (el_type == OCT_EL_USERS_SELECT) {
        for (size_t i = 0; i < m->n_users; i++)
            if (!m->users[i].disabled && !strcasecmp(m->users[i].name, nm)) {
                snprintf(id, cap, "U%llu", (unsigned long long)m->users[i].user_id);
                return 0;
            }
        return -1;
    }
    for (size_t i = 0; i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind == OCW_CHANNEL_KIND_DM) {
            if (el_type != OCT_EL_CONVERSATIONS_SELECT || c->n_peers || !c->peer_id) continue;
            const char *pn = NULL;
            for (size_t u = 0; u < m->n_users && !pn; u++)
                if (m->users[u].user_id == c->peer_id) pn = m->users[u].name;
            if (pn && !strcasecmp(pn, nm)) { snprintf(id, cap, "D%llu", (unsigned long long)c->channel_id); return 0; }
            continue;
        }
        if (c->kind != OCW_CHANNEL_KIND || !c->name || strcasecmp(c->name, nm)) continue;
        snprintf(id, cap, "C%llu", (unsigned long long)c->channel_id);
        return 0;
    }
    return -1;
}

int oca_views_pick(const oca_model *m, int el_type, int multi, const char *typed, char *out, size_t cap, char *err, size_t ecap) {
    size_t n = 0;
    int count = 0;
    out[0] = '\0';
    err[0] = '\0';
    if (!m || !typed) return -1;
    for (const char *p = typed; ; ) {
        const char *comma = strchr(p, ',');
        size_t k = comma ? (size_t)(comma - p) : strlen(p);
        char nm[96];
        snprintf(nm, sizeof nm, "%.*s", (int)(k < sizeof nm ? k : sizeof nm - 1), p);
        char *s = nm;
        while (*s == ' ' || *s == '\t') s++;
        size_t l = strlen(s);
        while (l && (s[l - 1] == ' ' || s[l - 1] == '\t')) s[--l] = '\0';
        if (*s == '@' || *s == '#') s++;
        if (*s) {
            char id[32];
            if (pick_one(m, el_type, s, id, sizeof id) != 0) {
                snprintf(err, ecap, "no %s is named %s", el_type == OCT_EL_USERS_SELECT ? "person" : "conversation", s);
                return -1;
            }
            if (++count > 1 && !multi) { snprintf(err, ecap, "only one may be chosen"); return -1; }
            int w = snprintf(out + n, cap - n, "%s%s", n ? "\n" : "", id);
            if (w < 0 || (size_t)w >= cap - n) { snprintf(err, ecap, "too many"); return -1; }
            n += (size_t)w;
        }
        if (!comma) break;
        p = comma + 1;
    }
    return 0;
}

void oca_model_free(oca_model *m) {
    free(m->app_options);
    m->app_options = NULL;
    m->app_options_req = 0;
    for (size_t i = 0; i < m->n_modals; i++) appview_clear(&m->modals[i]);
    m->n_modals = 0;
    for (size_t i = 0; i < m->n_homes; i++) appview_clear(&m->homes[i]);
    m->n_homes = 0;
    for (size_t i = 0; i < m->n_ephemerals; i++) { free(m->ephemerals[i].body); free(m->ephemerals[i].blocks); }
    m->n_ephemerals = 0;
    free(m->app_cmds); m->app_cmds = NULL; m->n_app_cmds = 0; m->app_cmds_have = 0;
    free(m->apps); m->apps = NULL; m->n_apps = 0;
    free(m->apps_next); m->apps_next = NULL; m->n_apps_next = 0;
    free(m->app_dels); m->app_dels = NULL; m->n_app_dels = 0;
    free(m->app_links); m->app_links = NULL; m->n_app_links = 0; m->app_links_have = 0;
    free(m->app_grants); m->app_grants = NULL; m->n_app_grants = 0; m->app_grants_have = 0;
    free(m->starred); m->starred = NULL; m->n_starred = 0;
    oca_versions_free(m->versions); m->versions = NULL;
    free(m->reminders); m->reminders = NULL; m->n_reminders = 0;
    free(m->dfiles); m->dfiles = NULL; m->n_dfiles = 0;
    oct_rt_linkifiers_set(NULL, 0);
    lks_free(m);
    free(m->tasks); m->tasks = NULL; m->n_tasks = m->cap_tasks = 0;
    free(m->rn_body); m->rn_body = NULL; m->rn_ready = 0;
    free(m->refused_text); m->refused_text = NULL;
    free(m->my_conns); m->my_conns = NULL; m->n_my_conns = 0;
    free(m->all_conns); m->all_conns = NULL; m->n_all_conns = 0;
    free(m->call_hist);
    m->call_hist = NULL; m->n_call_hist = 0;
    oca_call_page_view_free(m->call_page);
    m->call_page = NULL;
    memset(m->pdms, 0, sizeof m->pdms);
    m->n_pdms = 0;
    free(m->sum_notices);
    free(m->ws_settings);
    free(m->mail_mine.allow); free(m->mail_channel.allow);
    free(m->chanmem_via);
    for (size_t i = 0; i < m->n_groups; i++) free(m->groups[i]);
    free(m->groups);
    free(m->group_gen);
    free(m->listen_ready);
    free(m->preview_ready);
    for (uint8_t i = 0; i < m->n_stt_words; i++) free(m->stt_words[i].text);
    for (uint8_t i = 0; i < m->n_vm_stt; i++) free(m->vm_stt[i].text);
    m->n_stt_words = 0;
    for (uint8_t i = 0; i < m->n_fetched; i++) free(m->fetched[i].data);
    for (size_t i = 0; i < m->n_channels; i++) channel_free(&m->channels[i]);
    free(m->channels);
    free(m->presence);
    free(m->typing);
    for (size_t i = 0; i < m->n_thread_msgs; i++) msg_free(&m->thread_msgs[i]);
    free(m->thread_msgs);
    for (size_t i = 0; i < m->n_search; i++) free(m->search_results[i].snippet);
    free(m->search_results);
    free(m->reactors);
    free(m->voters);
    free(m->cemoji); m->cemoji = NULL; m->n_cemoji = m->cap_cemoji = 0;
    oca_model_close_summary(m);
    for (size_t i = 0; i < m->n_pins; i++) free(m->pins[i].body);
    free(m->pins);
    free(m->chanmem);
    for (size_t i = 0; i < m->n_saved; i++) free(m->saved[i].body);
    free(m->saved);
    for (size_t i = 0; i < m->n_drafts; i++) { free(m->drafts[i].body); free(m->drafts[i].recipients); free(m->drafts[i].name); }
    free(m->drafts);
    for (size_t i = 0; i < m->n_scheds; i++) free(m->scheds[i].body);
    free(m->scheds);
    for (size_t i = 0; i < m->n_activity; i++) free(m->activity[i].text);
    free(m->activity);
    for (size_t i = 0; i < m->n_threads; i++) free(m->threads[i].preview);
    free(m->threads);
    free(m->files);
    free(m->sfiles);
    free(m->users);
    free(m->pfvals);
    free(m->webhooks);
    free(m->settings);
    free(m->audit);
    free(m->srvalerts);
    memset(m, 0, sizeof *m);
}

/* Upsert a synced setting keyed on `key` (grow the bucket as needed). */
static void setting_upsert(oca_model *m, const char *key, const char *value) {
    if (!key || !key[0]) return;
    for (size_t i = 0; i < m->n_settings; i++)
        if (strcmp(m->settings[i].key, key) == 0) {
            snprintf(m->settings[i].value, sizeof m->settings[i].value, "%s", value ? value : "");
            m->settings[i].gen = m->settings_gen;
            return;
        }
    if (m->n_settings == m->cap_settings) {
        size_t cap = m->cap_settings ? m->cap_settings * 2 : 8;
        oca_setting *ns = realloc(m->settings, cap * sizeof *ns);
        if (!ns) return;
        m->settings = ns; m->cap_settings = cap;
    }
    oca_setting *s = &m->settings[m->n_settings++];
    snprintf(s->key, sizeof s->key, "%s", key);
    snprintf(s->value, sizeof s->value, "%s", value ? value : "");
    s->gen = m->settings_gen;
}

void oca_model_setting_put(oca_model *m, const char *key, const char *value) {
    if (value && value[0]) { setting_upsert(m, key, value); return; }
    for (size_t i = 0; key && i < m->n_settings; i++)
        if (strcmp(m->settings[i].key, key) == 0) { m->settings[i] = m->settings[--m->n_settings]; return; }
}

/* The snapshot is whole: what it did not have is gone. */
static void settings_whole(oca_model *m) {
    size_t k = 0;
    for (size_t i = 0; i < m->n_settings; i++) if (m->settings[i].gen == m->settings_gen) m->settings[k++] = m->settings[i];
    m->n_settings = k;
    m->settings_synced = 1;
}

/* --- drafts (REQ-223, ARCH-101) ------------------------------------------ */

/* The composer's draft for a conversation: never a named one. */
static oca_draft_view *draft_find(oca_model *m, uint64_t cid, uint64_t root) {
    for (size_t i = 0; i < m->n_drafts; i++)
        if (m->drafts[i].channel_id == cid && m->drafts[i].thread_root == root && !m->drafts[i].name)
            return &m->drafts[i];
    return NULL;
}

/* A named draft (REQ-223), by the server's id: written over, or gone with an
 * empty body. */
static void named_draft_apply(oca_model *m, uint64_t id, uint64_t cid, uint64_t root, uint64_t updated_ms,
                              const char *body, const char *name) {
    oca_draft_view *d = NULL;
    for (size_t i = 0; i < m->n_drafts; i++)
        if (m->drafts[i].name && m->drafts[i].id == id) { d = &m->drafts[i]; break; }
    if (!body || !body[0]) {
        if (!d) return;
        free(d->body); free(d->recipients); free(d->name);
        *d = m->drafts[--m->n_drafts];
        return;
    }
    if (!d) {
        if (m->n_drafts == m->cap_drafts) {
            size_t nc = m->cap_drafts ? m->cap_drafts * 2 : 8;
            oca_draft_view *g = realloc(m->drafts, nc * sizeof *g);
            if (!g) return;
            m->drafts = g; m->cap_drafts = nc;
        }
        d = &m->drafts[m->n_drafts++];
        memset(d, 0, sizeof *d);
        d->id = id; d->channel_id = cid; d->thread_root = root;
    }
    free(d->body); d->body = strdup(body);
    free(d->name); d->name = strdup(name && name[0] ? name : "Draft");
    d->updated_ms = updated_ms;
    d->gen = m->draft_gen;
    d->offline = 0;
}

size_t oca_model_named_drafts(const oca_model *m, uint64_t channel_id, const oca_draft_view **out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; m && i < m->n_drafts; i++) {
        const oca_draft_view *d = &m->drafts[i];
        if (!d->name || d->channel_id != channel_id) continue;
        if (out && n < cap) {
            /* Newest first: insert in order. */
            size_t at = n;
            while (at > 0 && out[at - 1]->updated_ms < d->updated_ms) { out[at] = out[at - 1]; at--; }
            out[at] = d;
        }
        n++;
    }
    return n;
}

/* Upsert, or remove when the body is empty — the daemon reports a deletion as a
 * draft with no text, so both directions arrive through the one frame. */
static void draft_apply(oca_model *m, uint64_t cid, uint64_t root,
                        uint64_t updated_ms, const char *body, const char *recipients) {
    oca_draft_view *d = draft_find(m, cid, root);
    if (!body || !body[0]) {
        if (!d) return;
        free(d->body);
        free(d->recipients);
        free(d->name);
        *d = m->drafts[--m->n_drafts];            /* dense; order is not meaningful */
        return;
    }
    if (!d) {
        if (m->n_drafts == m->cap_drafts) {
            size_t nc = m->cap_drafts ? m->cap_drafts * 2 : 8;
            oca_draft_view *g = realloc(m->drafts, nc * sizeof *g);
            if (!g) return;
            m->drafts = g; m->cap_drafts = nc;
        }
        d = &m->drafts[m->n_drafts++];
        memset(d, 0, sizeof *d);
        d->channel_id = cid; d->thread_root = root;
    }
    free(d->body);
    d->body = strdup(body);
    /* Recipients travel with the body, and NULL means "not stated" rather than
     * "nobody": a device-sync push that omits them must not wipe the ones this
     * client just chose. */
    if (recipients) { free(d->recipients); d->recipients = strdup(recipients); }
    d->updated_ms = updated_ms;
    d->gen = m->draft_gen;
    d->offline = 0;                               /* a local write marks it after */
}

const char *oca_model_draft(const oca_model *m, uint64_t channel_id, uint64_t thread_root) {
    oca_draft_view *d = draft_find((oca_model *)m, channel_id, thread_root);
    return d ? d->body : NULL;
}

int oca_model_has_draft(const oca_model *m, uint64_t channel_id) {
    for (size_t i = 0; i < m->n_drafts; i++)
        if (m->drafts[i].channel_id == channel_id && !m->drafts[i].name) return 1;
    return 0;
}

void oca_model_drafts_begin(oca_model *m) { if (m) m->draft_gen++; }

/* --- scheduled messages (REQ-224, ARCH-102) ------------------------------ */

static void sched_apply(oca_model *m, uint64_t id, uint64_t cid, uint64_t at,
                        uint8_t state, const char *body, const char *fail) {
    oca_sched_view *d = NULL;
    for (size_t i = 0; i < m->n_scheds; i++) if (m->scheds[i].id == id) { d = &m->scheds[i]; break; }
    /* GONE is a cancellation, and SENT means it is a message now — either way it
     * stops being something waiting to happen. */
    if (state == OCW_SCHED_GONE || state == OCW_SCHED_SENT) {
        if (!d) return;
        free(d->body);
        *d = m->scheds[--m->n_scheds];
        return;
    }
    if (!d) {
        if (m->n_scheds == m->cap_scheds) {
            size_t nc = m->cap_scheds ? m->cap_scheds * 2 : 8;
            oca_sched_view *g = realloc(m->scheds, nc * sizeof *g);
            if (!g) return;
            m->scheds = g; m->cap_scheds = nc;
        }
        d = &m->scheds[m->n_scheds++];
        d->body = NULL;
    }
    free(d->body);
    d->id = id; d->channel_id = cid; d->send_at_ms = at; d->state = state;
    d->body = strdup(body ? body : "");
    snprintf(d->fail, sizeof d->fail, "%s", fail ? fail : "");
    d->gen = m->sched_gen;
}

size_t oca_model_scheduled_failed(const oca_model *m) {
    size_t n = 0;
    for (size_t i = 0; m && i < m->n_scheds; i++)
        if (m->scheds[i].state == OCW_SCHED_FAILED) n++;
    return n;
}

void oca_model_draft_local(oca_model *m, uint64_t channel_id, uint64_t thread_root,
                          const char *body) {
    /* Channel 0 is the New message pane's unaddressed draft (REQ-229) and is a
     * real key here: refusing it meant the pane's own "Saved" could only ever
     * come from another device, because the daemon does not echo a draft to the
     * connection that wrote it. */
    if (!m) return;
    draft_apply(m, channel_id, thread_root, 0, body, NULL);
    oca_draft_view *d = draft_find(m, channel_id, thread_root);
    if (d) d->offline = !m->authed;
}

void oca_model_draft_local_to(oca_model *m, const char *recipients, const char *body) {
    if (!m) return;
    draft_apply(m, 0, 0, 0, body, recipients ? recipients : "");
    oca_draft_view *d = draft_find(m, 0, 0);
    if (d) d->offline = !m->authed;
}

const char *oca_model_draft_recipients(const oca_model *m) {
    const oca_draft_view *d = m ? draft_find((oca_model *)m, 0, 0) : NULL;
    return d ? d->recipients : NULL;
}

size_t oca_model_tidy_candidates(const oca_model *m, uint64_t now_ms, uint64_t *out, size_t cap) {
    size_t n = 0;
    if (!m) return 0;
    for (size_t i = 0; i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind != OCW_CHANNEL_KIND || !c->joined || c->archived || c->call_id || !c->may_leave) continue;
        if (!c->last_visit || now_ms < c->last_visit || now_ms - c->last_visit <= OCA_TIDY_AGE_MS) continue;
        if (n < cap && out) {   /* oldest visit first: an insertion into what is kept */
            size_t at = n;
            while (at > 0) {
                const oca_channel *p = oca_model_channel((oca_model *)m, out[at - 1]);
                if (!p || p->last_visit <= c->last_visit) break;
                out[at] = out[at - 1];
                at--;
            }
            out[at] = c->channel_id;
        }
        n++;
    }
    return n;
}

const char *oca_model_setting(const oca_model *m, const char *key) {
    if (!key) return NULL;
    for (size_t i = 0; i < m->n_settings; i++)
        if (strcmp(m->settings[i].key, key) == 0) return m->settings[i].value;
    return NULL;
}

/* Advance a member's read cursor in a channel (grow the list as needed). */
static void reader_advance(oca_channel *c, uint64_t user_id, uint64_t message_id) {
    for (size_t i = 0; i < c->n_readers; i++)
        if (c->readers[i].user_id == user_id) {
            if (message_id > c->readers[i].message_id) c->readers[i].message_id = message_id;
            return;
        }
    if (c->n_readers == c->cap_readers) {
        size_t cap = c->cap_readers ? c->cap_readers * 2 : 8;
        oca_read_cursor_view *nr = realloc(c->readers, cap * sizeof *nr);
        if (!nr) return;
        c->readers = nr; c->cap_readers = cap;
    }
    c->readers[c->n_readers].user_id = user_id;
    c->readers[c->n_readers].message_id = message_id;
    c->n_readers++;
}

size_t oca_model_seen_by(const oca_model *m, uint64_t channel_id, uint64_t message_id,
                        uint64_t exclude, uint64_t *out, size_t cap) {
    oca_channel *c = oca_model_channel((oca_model *)m, channel_id);
    if (!c || message_id == 0 || !oca_model_receipts_on(m)) return 0;   /* the workspace has none */
    size_t n = 0;
    for (size_t i = 0; i < c->n_readers && n < cap; i++)
        if (c->readers[i].user_id != exclude && c->readers[i].message_id >= message_id)
            out[n++] = c->readers[i].user_id;
    return n;
}

/* The roster entry's shown name: its name, marked once they are removed. */
static void user_relabel(oca_member *u) {
    snprintf(u->label, sizeof u->label, "%s%s", u->name, u->disabled ? " (deactivated)" : "");
}

/* Upsert a roster entry keyed on user_id. */
static void user_upsert(oca_model *m, uint64_t user_id, const char *name, uint8_t role,
                        uint8_t disabled, uint64_t avatar_id) {
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == user_id) {
            snprintf(m->users[i].name, sizeof m->users[i].name, "%s", name ? name : "");
            m->users[i].role = role; m->users[i].disabled = disabled;
            m->users[i].avatar_id = avatar_id;                    /* */
            user_relabel(&m->users[i]);
            return;
        }
    if (m->n_users == m->cap_users) {
        size_t cap = m->cap_users ? m->cap_users * 2 : 16;
        oca_member *nu = realloc(m->users, cap * sizeof *nu);
        if (!nu) return;
        m->users = nu; m->cap_users = cap;
    }
    oca_member *u = &m->users[m->n_users++];
    memset(u, 0, sizeof *u);
    u->user_id = user_id; u->role = role; u->disabled = disabled;
    u->avatar_id = avatar_id;
    snprintf(u->name, sizeof u->name, "%s", name ? name : "");
    user_relabel(u);
}

/* Update a roster member's role/disabled without disturbing its name (a
 * USER_UPDATED carries no name); upsert with an empty name if unseen. */
static void user_update_role(oca_model *m, uint64_t user_id, uint8_t role, uint8_t disabled) {
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == user_id) {
            m->users[i].role = role; m->users[i].disabled = disabled;
            user_relabel(&m->users[i]);
            return;
        }
    user_upsert(m, user_id, "", role, disabled, 0);
}

const char *oca_model_user_name(const oca_model *m, uint64_t user_id) {
    if (oca_model_is_workspace_sender(m, user_id)) return "Workspace";
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == user_id) return m->users[i].label;
    return "";
}

int oca_model_is_workspace_sender(const oca_model *m, uint64_t user_id) {
    return m && user_id && user_id == m->ws_sender;
}

int oca_model_dm_room(const oca_model *m, const oca_channel *c) {
    if (!m || !c || c->kind != OCW_CHANNEL_KIND_DM || c->e2e || (!c->n_peers && (!c->peer_id || c->peer_id == m->user_id))) return 0;
    if (!c->n_peers && oca_model_is_workspace_sender(m, c->peer_id)) return 0;
    int in = c->n_peers ? c->n_peers : 2;
    return in <= (int)OCW_MAX_GROUP_DM ? (int)OCW_MAX_GROUP_DM + 1 - in : 0;
}

int oca_model_activity_from(const oca_model *m, const oca_activity_view *a, int from) {
    if (!a) return 0;
    if (from == OCA_ACT_FROM_ANYONE) return 1;
    int agent = oca_model_user_is_agent(m, a->actor_id);
    if (from == OCA_ACT_FROM_AGENTS) return agent;
    return !agent && a->actor_id && !oca_model_is_workspace_sender(m, a->actor_id);
}

const char *oca_model_profile_value(const oca_model *m, uint64_t user_id, uint64_t field_id) {
    for (size_t i = 0; m && i < m->n_pfvals; i++)
        if (m->pfvals[i].user_id == user_id && m->pfvals[i].field_id == field_id) return m->pfvals[i].value;
    return "";
}

static int ci_eq(const char *a, const char *b) {
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return *a == *b;
}

const oca_member *oca_model_ooo_active(const oca_model *m, uint64_t user_id, uint64_t now_ms) {
    if (!m || !user_id) return NULL;
    for (size_t i = 0; i < m->n_users; i++) {
        const oca_member *u = &m->users[i];
        if (u->user_id != user_id) continue;
        return (u->ooo_end && u->ooo_start <= now_ms && now_ms < u->ooo_end) ? u : NULL;
    }
    return NULL;
}

const oca_member *oca_model_ooo_for_compose(const oca_model *m, uint64_t channel_id,
                                          const char *draft, uint64_t now_ms) {
    if (!m) return NULL;
    /* The other person of a one-to-one DM. */
    for (size_t i = 0; i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->channel_id != channel_id) continue;
        if (c->kind == OCW_CHANNEL_KIND_DM && c->peer_id && c->peer_id != m->user_id) {
            const oca_member *u = oca_model_ooo_active(m, c->peer_id, now_ms);
            if (u) return u;
        }
        break;
    }
    /* Anyone mentioned, by id or by the name the roster shows. */
    if (!draft || !draft[0]) return NULL;
    oct_mention ms[OCT_MENTION_MAX];
    size_t n = oct_mention_scan(draft, strlen(draft), ms, OCT_MENTION_MAX);
    if (n > OCT_MENTION_MAX) n = OCT_MENTION_MAX;
    for (size_t k = 0; k < n; k++) {
        if (ms[k].kind != OCT_MENTION_USER) continue;
        for (size_t i = 0; i < m->n_users; i++) {
            const oca_member *u = &m->users[i];
            if (u->user_id == m->user_id) continue;
            int hit = ms[k].user_id ? ms[k].user_id == u->user_id
                                    : (ci_eq(ms[k].name, u->name) || ci_eq(ms[k].name, u->label));
            if (hit && oca_model_ooo_active(m, u->user_id, now_ms)) return u;
        }
    }
    return NULL;
}

void oca_model_ooo_label(const oca_member *mem, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0';
    if (!mem || !mem->ooo_end) return;
    static const char *MON[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    /* The last moment it holds, so an end at midnight reads as the day before. */
    time_t t = (time_t)((mem->ooo_end - 1) / 1000);
    time_t nowt = model_time();
    struct tm lt, nt;
    ocs_localtime_r(&t, &lt);
    ocs_localtime_r(&nowt, &nt);
    if (lt.tm_year == nt.tm_year)
        snprintf(out, cap, "Out of office until %d %s", lt.tm_mday, MON[lt.tm_mon]);
    else
        snprintf(out, cap, "Out of office until %d %s %d", lt.tm_mday, MON[lt.tm_mon], lt.tm_year + 1900);
}

int oca_model_user_disabled(const oca_model *m, uint64_t user_id) {
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == user_id) return m->users[i].disabled;
    return 0;
}

uint32_t    oca_model_max_users(const oca_model *m)       { return m->max_users; }
const char *oca_model_workspace_audience(const oca_model *m) {
    return m ? m->workspace_audience : "";
}

const char *oca_model_workspace_name(const oca_model *m)  { return m->workspace_name; }
const char *oca_model_server_build(const oca_model *m)    { return m->server_build; }

/* ---- read-aloud (ARCH-111) ---------------------------------------------- */

int oca_model_has_capability(const oca_model *m, const char *name) {
    if (!m || !name || !*name) return 0;
    size_t n = strlen(name);
    for (const char *p = m->capabilities; *p;) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len == n && strncmp(p, name, n) == 0) return 1;   /* whole names only */
        if (!comma) break;
        p = comma + 1;
    }
    return 0;
}
uint8_t     oca_model_tts_available(const oca_model *m)   { return (uint8_t)oca_model_has_capability(m, OCW_CAP_TTS); }
uint8_t     oca_model_export_available(const oca_model *m) { return (uint8_t)oca_model_has_capability(m, OCW_CAP_H264_EXPORT); }
uint8_t     oca_model_stt_available(const oca_model *m)   { return (uint8_t)oca_model_has_capability(m, OCW_CAP_STT); }
uint8_t     oca_model_calls_available(const oca_model *m) { return (uint8_t)oca_model_has_capability(m, OCW_CAP_CALLS); }
uint8_t     oca_model_summarize_available(const oca_model *m) {
    return (uint8_t)oca_model_has_capability(m, OCW_CAP_SUMMARIZE);
}

int oca_model_stt_take_words(oca_model *m, uint64_t channel_id, uint64_t thread_root, char **text) {
    for (uint8_t i = 0; i < m->n_stt_words; i++) {
        if (m->stt_words[i].channel_id != channel_id || m->stt_words[i].thread_root != thread_root) continue;
        *text = m->stt_words[i].text;
        memmove(&m->stt_words[i], &m->stt_words[i + 1], (size_t)(m->n_stt_words - i - 1) * sizeof m->stt_words[0]);
        m->n_stt_words--;
        return 1;
    }
    return 0;
}
uint8_t     oca_model_tts_voice_count(const oca_model *m) { return m->n_voices; }
const char *oca_model_tts_preview(const oca_model *m)     { return m->tts_preview; }

const oca_voice *oca_model_tts_voice(const oca_model *m, uint8_t i) {
    return i < m->n_voices ? &m->voices[i] : NULL;
}

const char *oca_model_tts_voice_label(const oca_model *m, const char *voice_id) {
    for (uint8_t i = 0; voice_id && i < m->n_voices; i++)
        if (strcmp(m->voices[i].id, voice_id) == 0) return m->voices[i].label;
    return "";
}

uint64_t oca_model_listening_channel(const oca_model *m) { return m->listen_channel; }
uint8_t  oca_model_listen_queued(const oca_model *m)     { return m->n_listen_queue; }
uint64_t oca_model_listen_playing(const oca_model *m)    { return m->listen_playing; }
uint32_t oca_model_listen_skipped(const oca_model *m)    { return m->listen_skipped; }

int oca_model_preview_take_audio(oca_model *m, uint8_t **mp4, size_t *len) {
    if (!m || !m->preview_ready) return 0;
    *mp4 = m->preview_ready;
    *len = m->preview_ready_len;
    m->preview_ready = NULL;
    m->preview_ready_len = 0;
    return 1;
}

uint64_t oca_model_listen_take_audio(oca_model *m, uint8_t **mp4, size_t *len) {
    if (!m->listen_ready) return 0;
    *mp4 = m->listen_ready;
    *len = m->listen_ready_len;
    uint64_t id = m->listen_ready_id;
    m->listen_ready = NULL;
    m->listen_ready_len = 0;
    m->listen_ready_id = 0;
    m->listen_playing = id;
    return id;
}
const char *oca_model_deployment_name(const oca_model *m) {
    switch (m->deployment_mode) {
        case 1:  return "managed";
        default: return "self-hosted";
    }
}

uint64_t oca_model_user_id(const oca_model *m, const char *name) {
    if (!name) return 0;
    for (size_t i = 0; i < m->n_users; i++)
        if (strcmp(m->users[i].name, name) == 0) return m->users[i].user_id;
    return 0;
}

void oca_model_close_search(oca_model *m) {
    for (size_t i = 0; i < m->n_search; i++) free(m->search_results[i].snippet);
    free(m->search_results);
    m->search_results = NULL;
    m->n_search = m->cap_search = 0;
    m->search_open = 0;
    m->search_truncated = 0;
    m->search_answered = 0;
    m->search_query[0] = '\0';
    m->search_scope = 0;
}

void oca_model_search_begin(oca_model *m, const char *query) {
    oca_model_search_begin_scoped(m, query, 0);
}

void oca_model_search_begin_scoped(oca_model *m, const char *query, uint64_t scope) {
    oca_model_close_search(m);      /* drop any prior hits */
    m->search_open = 1;
    snprintf(m->search_query, sizeof m->search_query, "%s", query ? query : "");
    oct_searchq sq;
    oct_searchq_parse(m->search_query, &sq);
    m->search_scope = sq.in[0] ? 0 : scope;      /* a typed in: wins */
}

void oca_model_search_target(const oca_model *m, int view, uint64_t conv, oca_search_target *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->kind = OCA_ST_MESSAGES;
    snprintf(out->placeholder, sizeof out->placeholder, "Search messages");
    if (view == OCA_SV_FILES)  { out->kind = OCA_ST_FILES;  snprintf(out->placeholder, sizeof out->placeholder, "Search files");  return; }
    if (view == OCA_SV_PEOPLE) { out->kind = OCA_ST_PEOPLE; snprintf(out->placeholder, sizeof out->placeholder, "Search people"); return; }
    if (view != OCA_SV_CONVERSATION || !m || !conv) return;
    const oca_channel *c = oca_model_channel((oca_model *)m, conv);
    if (!c || c->e2e) return;                    /* the server cannot search it */
    out->scope = conv;
    if (c->kind == OCW_CHANNEL_KIND_DM) {
        char t[128] = "";
        oca_model_dm_title(m, c, t, sizeof t);
        snprintf(out->placeholder, sizeof out->placeholder, "Search %s", t[0] ? t : "this conversation");
    } else {
        snprintf(out->placeholder, sizeof out->placeholder, "Search #%s", c->name && c->name[0] ? c->name : "channel");
    }
}

void oca_model_close_reactlist(oca_model *m) {
    free(m->reactors);
    m->reactors = NULL;
    m->n_reactors = m->cap_reactors = 0;
    m->reactlist_open = 0;
    m->reactlist_message = 0;
    m->reactlist_resend = 0;
}

void oca_model_reactlist_begin(oca_model *m, uint64_t message_id) {
    oca_model_close_reactlist(m);   /* drop any prior reactors */
    m->reactlist_open = 1;
    m->reactlist_message = message_id;
}

void oca_model_close_voterlist(oca_model *m) {
    free(m->voters);
    m->voters = NULL;
    m->n_voters = m->cap_voters = 0;
    m->voterlist_open = 0;
    m->voterlist_message = 0;
}

void oca_model_voterlist_begin(oca_model *m, uint64_t message_id) {
    oca_model_close_voterlist(m);
    m->voterlist_open = 1;
    m->voterlist_message = message_id;
}

const oca_poll_view *oca_model_poll(const oca_model *m, uint64_t channel_id, uint64_t message_id) {
    const oca_channel *c = oca_model_channel((oca_model *)m, channel_id);
    for (size_t i = 0; c && i < c->n_msgs; i++)
        if (c->msgs[i].message_id == message_id) return c->msgs[i].poll;
    for (size_t i = 0; i < m->n_thread_msgs; i++)
        if (m->thread_msgs[i].message_id == message_id) return m->thread_msgs[i].poll;
    return NULL;
}

const oca_todo_view *oca_model_todo(const oca_model *m, uint64_t channel_id, uint64_t message_id) {
    const oca_channel *c = oca_model_channel((oca_model *)m, channel_id);
    for (size_t i = 0; c && i < c->n_msgs; i++)
        if (c->msgs[i].message_id == message_id) return c->msgs[i].deleted ? NULL : c->msgs[i].todo;
    for (size_t i = 0; i < m->n_thread_msgs; i++)
        if (m->thread_msgs[i].message_id == message_id) return m->thread_msgs[i].deleted ? NULL : m->thread_msgs[i].todo;
    return NULL;
}

/* Fold a poll the daemon sent into message `msg` (REQ-225). The definition
 * and tallies replace what was there; the selection only when the daemon
 * said whose it is -- a tally pushed to everyone keeps the one already held. */
static void msg_set_poll(oca_msg *msg, const oca_poll_view *pv) {
    if (msg->deleted || !pv) return;
    uint16_t had = msg->poll ? msg->poll->mine : 0;
    if (!msg->poll && !(msg->poll = malloc(sizeof *msg->poll))) return;
    *msg->poll = *pv;
    if (!(pv->flags & OCW_POLL_HAS_MINE)) msg->poll->mine = had;
    msg->poll->flags &= (uint8_t)~OCW_POLL_HAS_MINE;
}

void oca_model_close_pinlist(oca_model *m) {
    for (size_t i = 0; i < m->n_pins; i++) free(m->pins[i].body);
    free(m->pins);
    m->pins = NULL;
    m->n_pins = m->cap_pins = 0;
    m->pinlist_open = 0;
    m->pinlist_loading = 0;
    m->pinlist_channel = 0;
}

void oca_model_close_summary(oca_model *m) {
    oca_summary_view_free(&m->summary);
    free(m->summary_error);
    m->summary_error = NULL;
    m->summary_open = m->summary_loading = m->summary_scope = m->summary_status = 0;
    m->summary_req = 0;
    m->summary_position = -1;
    m->summary_resend = 0;
    m->summary_notice = 0;
    m->summary_channel = m->summary_start = m->summary_end = 0;
    m->summary_attachment = 0;
    m->summary_file_name[0] = '\0';
}

int oca_model_summary_notice_take(oca_model *m, oca_summary_notice *out) {
    for (size_t i = 0; m && i < m->n_sum_notices; i++)
        if (!m->sum_notices[i].toasted) {
            m->sum_notices[i].toasted = 1;
            *out = m->sum_notices[i];
            return 1;
        }
    return 0;
}

const oca_summary_notice *oca_model_summary_notice(const oca_model *m, uint64_t id) {
    for (size_t i = 0; m && i < m->n_sum_notices; i++)
        if (m->sum_notices[i].id == id) return &m->sum_notices[i];
    return NULL;
}

void oca_model_summary_notice_drop(oca_model *m, uint64_t id) {
    for (size_t i = 0; m && i < m->n_sum_notices; i++)
        if (m->sum_notices[i].id == id) {
            memmove(&m->sum_notices[i], &m->sum_notices[i + 1], (m->n_sum_notices - i - 1) * sizeof *m->sum_notices);
            m->n_sum_notices--;
            return;
        }
}

void oca_model_summary_begin(oca_model *m, uint64_t channel_id, uint8_t scope, uint64_t start_ms,
                            uint64_t end_ms, uint32_t req_id) {
    oca_model_close_summary(m);
    m->summary_open = 1;
    m->summary_loading = 1;
    m->summary_channel = channel_id;
    m->summary_scope = scope;
    m->summary_start = start_ms;
    m->summary_end = end_ms;
    m->summary_req = req_id;
    m->summary_position = -1;
}

void oca_model_pinlist_begin(oca_model *m, uint64_t channel_id) {
    oca_model_close_pinlist(m);     /* drop any prior list */
    m->pinlist_open = 1;
    m->pinlist_loading = 1;
    m->pinlist_channel = channel_id;
}

void oca_model_chanmem_begin(oca_model *m, uint64_t channel_id) {
    m->n_chanmem = 0;                 /* keep the allocation, drop the rows */
    m->n_chanmem_via = 0;
    m->chanmem_channel = channel_id;
    m->chanmem_loading = 1;
}

void oca_model_files_asked(oca_model *m, int search, uint64_t channel_id) {
    if (m->n_freq == sizeof m->freq / sizeof m->freq[0]) {   /* full: the oldest is long lost */
        memmove(&m->freq[0], &m->freq[1], (m->n_freq - 1) * sizeof m->freq[0]);
        m->n_freq--;
    }
    m->freq[m->n_freq].search = (uint8_t)(search ? 1 : 0);
    m->freq[m->n_freq].ch = channel_id;
    m->n_freq++;
}

static int ci_has(const char *hay, const char *q) {
    size_t n = strlen(q);
    if (!n) return 0;
    for (const char *p = hay; *p; p++) {
        size_t k = 0;
        while (k < n && p[k] && tolower((unsigned char)p[k]) == tolower((unsigned char)q[k])) k++;
        if (k == n) return 1;
    }
    return 0;
}

size_t oca_model_search_channels(const oca_model *m, const char *q, size_t *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; m && q && i < m->n_channels && n < cap; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->kind != OCW_CHANNEL_KIND || (!c->joined && !c->is_public) || !c->name) continue;
        if (ci_has(c->name, q) || (c->topic && ci_has(c->topic, q))) out[n++] = i;
    }
    return n;
}

size_t oca_model_search_people(const oca_model *m, const char *q, size_t *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; m && q && i < m->n_users && n < cap; i++) {
        const oca_member *u = &m->users[i];
        if (u->disabled) continue;
        if (ci_has(u->name, q) || ci_has(u->label, q) || ci_has(u->title, q)) out[n++] = i;
    }
    return n;
}

void oca_model_close_filelist(oca_model *m) {
    free(m->files);
    m->files = NULL;
    m->n_files = m->cap_files = 0;
    m->files_more = 0;
    m->filelist_open = m->filelist_loading = 0;
    m->filelist_channel = 0;
    m->filelist_folder = 0;
    m->filelist_uploader = 0;
}

void oca_model_filelist_begin(oca_model *m, uint64_t channel_id) {
    oca_model_close_filelist(m);
    m->filelist_open = 1;
    m->filelist_loading = 1;
    m->filelist_channel = channel_id;
    m->filelist_uploader = 0;
}

void oca_model_close_saved(oca_model *m) {
    for (size_t i = 0; i < m->n_saved; i++) free(m->saved[i].body);
    free(m->saved);
    m->saved = NULL; m->n_saved = m->cap_saved = 0;
    m->saved_open = m->saved_loading = 0;
}
void oca_model_saved_begin(oca_model *m) {
    oca_model_close_saved(m);
    m->saved_open = 1; m->saved_loading = 1;
    m->n_tasks = 0;            /* listed again with them, whole */
}
/* One thread from the server: a list entry and the follow/read push are the same
 * frame, so this both inserts and replaces (the shape draft_apply uses). */
/* The Threads view's order, as the server lists it: newest activity first,
 * the newer root first between two at the same moment. A thread told of live,
 * or listed again, takes its place by that, not by when it arrived. */
static int thread_newer_first(const void *a, const void *b) {
    const oca_thread_view *x = a, *y = b;
    if (x->last_reply_at != y->last_reply_at) return x->last_reply_at > y->last_reply_at ? -1 : 1;
    return x->root_id > y->root_id ? -1 : x->root_id < y->root_id ? 1 : 0;
}

static void threads_order(oca_model *m) {
    if (m->n_threads > 1) qsort(m->threads, m->n_threads, sizeof *m->threads, thread_newer_first);
}

static void thread_apply(oca_model *m, const oca_ev *e) {
    oca_thread_view *t = NULL;
    for (size_t i = 0; i < m->n_threads; i++)
        if (m->threads[i].root_id == e->message_id) { t = &m->threads[i]; break; }
    if (!t) {
        if (m->n_threads == m->cap_threads) {
            size_t nc = m->cap_threads ? m->cap_threads * 2 : 16;
            oca_thread_view *g = realloc(m->threads, nc * sizeof *g);
            if (!g) return;
            m->threads = g; m->cap_threads = nc;
        }
        t = &m->threads[m->n_threads++];
        memset(t, 0, sizeof *t);
    }
    free(t->preview);
    t->root_id       = e->message_id;
    t->channel_id    = e->channel_id;
    t->root_author   = e->author_id;
    t->root_at       = e->server_time;
    t->last_reply_at = e->pinned_at;
    t->reply_count   = e->reply_count;
    t->unread        = e->unread_count;
    t->following     = e->following;
    t->preview       = e->body ? strdup(e->body) : NULL;
    t->action        = e->action;   /* REQ-058 */
    t->gen           = m->thread_gen;
    /* An unfollowed thread leaves the list the moment it is unfollowed: the view
     * is "threads I am in", and staying visible would make the button look
     * broken. The server agrees — the next list will not carry it. */
    if (!t->following) {
        free(t->preview);
        *t = m->threads[--m->n_threads];
    }
    threads_order(m);
}

void oca_model_threads_begin(oca_model *m) {
    if (!m) return;
    m->thread_gen++;
    m->threads_loading = 1;
}

uint32_t oca_model_thread_unread(const oca_model *m) {
    uint32_t n = 0;
    if (!m) return 0;
    for (size_t i = 0; i < m->n_threads; i++) n += m->threads[i].unread;
    return n;
}

void oca_model_close_activity(oca_model *m) {
    for (size_t i = 0; i < m->n_activity; i++) free(m->activity[i].text);
    free(m->activity);
    m->activity = NULL; m->n_activity = m->cap_activity = 0;
    m->activity_open = m->activity_loading = 0;
}
void oca_model_activity_begin(oca_model *m) {
    oca_model_close_activity(m);
    m->activity_open = 1; m->activity_loading = 1;
    /* Answers come back in the order asked: while an older request is still
     * out, what arrives is its, not this one's. Without the count the first
     * answer's end closed the list, and the rows of the filter just chosen
     * (Activity, then Unreads at once) were dropped: "Nothing unread here". */
    if (m->activity_pending < 255) m->activity_pending++;
}

void oca_model_close_weblist(oca_model *m) {
    free(m->webhooks);
    m->webhooks = NULL;
    m->n_webhooks = m->cap_webhooks = 0;
    m->weblist_open = 0;
    m->weblist_channel = 0;
}

void oca_model_close_invites(oca_model *m) {
    free(m->invites);
    m->invites = NULL;
    m->n_invites = m->cap_invites = 0;
    m->invites_open = m->invites_loading = 0;
}

void oca_model_close_sessions(oca_model *m) {
    free(m->sessions);
    m->sessions = NULL;
    m->n_sessions = m->cap_sessions = 0;
    m->sessions_open = m->sessions_loading = 0;
}

void oca_model_sessions_begin(oca_model *m) {
    oca_model_close_sessions(m);
    m->sessions_open = 1;
    m->sessions_loading = 1;
}

int oca_model_offers_local(const oca_model *m) {
    return !m->signin_kinds || (m->signin_kinds & (1u << OCW_SOURCE_LOCAL)) != 0;
}

int oca_model_offers_browser(const oca_model *m) {
    return !m->signin_kinds ||
           (m->signin_kinds & ((1u << OCW_SOURCE_RELAY) | (1u << OCW_SOURCE_OIDC))) != 0;
}

const char *oca_signin_provider_name(const char *id, size_t len) {
    static const struct { const char *id, *name; } KNOWN[] = {
        { "google", "Google" }, { "microsoft", "Microsoft" },
    };
    if (!id) return NULL;
    for (size_t k = 0; k < sizeof KNOWN / sizeof KNOWN[0]; k++) {
        size_t kl = strlen(KNOWN[k].id);
        if (len != kl) continue;
        size_t i = 0;
        while (i < kl && tolower((unsigned char)id[i]) == KNOWN[k].id[i]) i++;
        if (i == kl) return KNOWN[k].name;
    }
    return NULL;
}

const char *oca_model_signin_provider(const oca_model *m) {
    return m->signin_provider;
}

/* Name the provider only when every browser source names one: a source that
 * does not (the relay, which offers several) leaves the choice unknown. */
static void set_signin_provider(oca_model *m, const char *ids) {
    char out[sizeof m->signin_provider] = "";
    size_t n = 0;
    for (const char *p = ids ? ids : ""; *p; ) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len) {
            const char *name = oca_signin_provider_name(p, len);
            if (!name) { out[0] = '\0'; n = 0; break; }
            if (!strstr(out, name)) {
                int w = snprintf(out + n, sizeof out - n, "%s%s", n ? " or " : "", name);
                if (w < 0 || (size_t)w >= sizeof out - n) { out[0] = '\0'; n = 0; break; }
                n += (size_t)w;
            }
        }
        p += len;
        if (*p == '\n') p++;
    }
    snprintf(m->signin_provider, sizeof m->signin_provider, "%s", out);
}

void oca_model_invite_batch_begin(oca_model *m, int n) {
    m->invite_batch_n = n < 0 ? 0 : n > OCA_INVITE_BATCH_MAX ? OCA_INVITE_BATCH_MAX : n;
    m->invite_batch_asked = m->invite_batch_answered = 0;
}
int oca_model_invite_batch_done(const oca_model *m) {
    return m->invite_batch_n > 0 && m->invite_batch_answered >= m->invite_batch_n;
}
int oca_model_invite_batch_created(const oca_model *m) {
    int k = 0;
    for (int i = 0; i < m->invite_batch_answered; i++) k += m->invite_batch_ok[i];
    return k;
}
void oca_model_invite_batch_end(oca_model *m) { m->invite_batch_n = m->invite_batch_asked = m->invite_batch_answered = 0; }

/* An answer to the batch's next unanswered address: created, or refused with what was said. */
static int batch_answer(oca_model *m, int ok, const char *why) {
    if (m->invite_batch_n <= 0 || m->invite_batch_answered >= m->invite_batch_asked) return 0;
    int i = m->invite_batch_answered++;
    m->invite_batch_ok[i] = (uint8_t)(ok != 0);
    snprintf(m->invite_batch_why[i], sizeof m->invite_batch_why[i], "%s", ok ? "" : (why && why[0] ? why : "refused"));
    return 1;
}

void oca_model_invite_asked(oca_model *m, const char *email) {
    if (m->invite_batch_n > 0 && m->invite_batch_asked < m->invite_batch_n)
        snprintf(m->invite_batch_addr[m->invite_batch_asked++], sizeof m->invite_batch_addr[0], "%s", email ? email : "");
    snprintf(m->invite_asked_email, sizeof m->invite_asked_email, "%s", email ? email : "");
    /* The last invitation is spent the moment another is asked for: a frontend
     * waiting for the answer must not take the old one for it. */
    m->invite_token[0] = '\0';
    m->invite_email[0] = '\0';
}

/* How many may use a token, as a sentence: the "It works once." of a single
 * invitation, or the count a shared link is good for. */
static const char *invite_uses_text(uint16_t uses, char *buf, size_t cap) {
    if (uses == 1) return "It works once.";
    if (uses == 0) return "Anyone with it can join until it expires.";
    snprintf(buf, cap, "It works for up to %u people.", (unsigned)uses);
    return buf;
}

size_t oca_model_invitation_text(const oca_model *m, const char *address, const char *link,
                                char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!m->invite_token[0]) return 0;
    const char *name = m->workspace_name[0] ? m->workspace_name : NULL;
    const char *addr = address && address[0] ? address : NULL;
    char expires[40] = "";
    if (m->invite_expires) {
        time_t t = (time_t)(m->invite_expires / 1000u);
        struct tm tv;
        int ok = ocs_gmtime_r(&t, &tv) != NULL;
        if (ok) strftime(expires, sizeof expires, "%Y-%m-%d %H:%M UTC", &tv);
    }
    const char *role = m->invite_role == OCW_ROLE_OWNER ? "owner"
                     : m->invite_role == OCW_ROLE_ADMIN ? "admin" : "member";
    int n;
    if (m->invite_email[0]) {
        n = snprintf(out, cap,
            "You are invited to join %s%s%s on OpenChime, as %s %s.\n"
            "\n"
            "Workspace: %s\n"
            "Sign in: open the workspace in the OpenChime app, continue in your browser, and "
            "sign in as %s. That address must be able to sign in with %s.\n"
            "%s%s%s",
            name ? "the " : "", name ? name : "this workspace", name ? " workspace" : "",
            m->invite_role == OCW_ROLE_MEMBER ? "a" : "an", role,
            addr ? addr : "(the address you were given)",
            m->invite_email,
            m->signin_provider[0] ? m->signin_provider : "this workspace's sign-in provider",
            expires[0] ? "Expires: " : "", expires, expires[0] ? "\n" : "");
    } else if (link && link[0]) {
        /* The link first: it needs nothing installed. The token after, for a
         * person who has the app and would rather sign in there. */
        char uses[64];
        n = snprintf(out, cap,
            "You are invited to join %s%s%s on OpenChime, as %s %s.\n"
            "\n"
            "Workspace: %s\n"
            "Join: open this link in your browser and choose a username and password.\n"
            "%s\n"
            "In the OpenChime app instead: open the workspace, choose to create an account "
            "with an invite, and enter this invite token.\n"
            "Invite token: %s\n"
            "%s\n"
            "%s%s%s",
            name ? "the " : "", name ? name : "this workspace", name ? " workspace" : "",
            m->invite_role == OCW_ROLE_MEMBER ? "a" : "an", role,
            addr ? addr : "(the address you were given)",
            link,
            m->invite_token,
            invite_uses_text(m->invite_uses, uses, sizeof uses),
            expires[0] ? "Expires: " : "", expires, expires[0] ? "\n" : "");
    } else {
        char uses[64];
        n = snprintf(out, cap,
            "You are invited to join %s%s%s on OpenChime, as %s %s.\n"
            "\n"
            "Workspace: %s\n"
            "Sign in: open the workspace in the OpenChime app, choose to create an account "
            "with an invite, and enter this invite token with the username and password you "
            "want. %s\n"
            "Invite token: %s\n"
            "%s%s%s",
            name ? "the " : "", name ? name : "this workspace", name ? " workspace" : "",
            m->invite_role == OCW_ROLE_MEMBER ? "a" : "an", role,
            addr ? addr : "(the address you were given)",
            invite_uses_text(m->invite_uses, uses, sizeof uses),
            m->invite_token,
            expires[0] ? "Expires: " : "", expires, expires[0] ? "\n" : "");
    }
    if (n < 0) { out[0] = '\0'; return 0; }
    return (size_t)n < cap ? (size_t)n : cap - 1;
}

size_t oca_model_invitation_batch_text(const oca_model *m, const char *address, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!oca_model_invite_batch_done(m)) return 0;
    const char *name = m->workspace_name[0] ? m->workspace_name : NULL;
    const char *role = m->invite_role == OCW_ROLE_OWNER ? "owner"
                     : m->invite_role == OCW_ROLE_ADMIN ? "admin" : "member";
    size_t o = 0;
#define PUT(...) do { if (o < cap) { int k_ = snprintf(out + o, cap - o, __VA_ARGS__); if (k_ > 0) o += (size_t)k_; } } while (0)
    PUT("You are invited to join %s%s%s on OpenChime, as %s %s.\n\n"
        "Workspace: %s\n"
        "Sign in: open the workspace in the OpenChime app, continue in your browser, and "
        "sign in as the address you were invited at. That address must be able to sign in with %s.\n",
        name ? "the " : "", name ? name : "this workspace", name ? " workspace" : "",
        m->invite_role == OCW_ROLE_MEMBER ? "a" : "an", role,
        address && address[0] ? address : "(the address you were given)",
        m->signin_provider[0] ? m->signin_provider : "this workspace's sign-in provider");
    int first = 1;
    for (int i = 0; i < m->invite_batch_answered; i++) {
        if (!m->invite_batch_ok[i]) continue;
        PUT("%s%s", first ? "\nInvited: " : ", ", m->invite_batch_addr[i]);
        first = 0;
    }
    if (!first) PUT("\n");
    first = 1;
    for (int i = 0; i < m->invite_batch_answered; i++) {
        if (m->invite_batch_ok[i]) continue;
        PUT("%s%s (%s)", first ? "Not invited: " : ", ", m->invite_batch_addr[i], m->invite_batch_why[i]);
        first = 0;
    }
    if (!first) PUT("\n");
#undef PUT
    return o < cap ? o : cap - 1;
}

size_t oca_model_reset_text(const oca_model *m, const char *address, const char *link, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!m->reset_token[0]) return 0;
    const char *name = m->workspace_name[0] ? m->workspace_name : NULL;
    int n = snprintf(out, cap,
        "Your OpenChime password for %s%s%s was reset.\n"
        "\n"
        "Workspace: %s\n"
        "Set a new one: in the OpenChime app, open the workspace, choose \"Have a reset code?\" "
        "and enter this code.\n"
        "Reset code: %s\n"
        "%s%s%s"
        "It works once, for a day. Setting a new password signs you out everywhere.\n",
        name ? "the " : "", name ? name : "this workspace", name ? " workspace" : "",
        address && address[0] ? address : "(the address you were given)",
        m->reset_token,
        link && link[0] ? "Or open this link in a browser: " : "", link && link[0] ? link : "",
        link && link[0] ? "\n" : "");
    if (n < 0) { out[0] = '\0'; return 0; }
    return (size_t)n < cap ? (size_t)n : cap - 1;
}

void oca_model_invites_begin(oca_model *m) {
    oca_model_close_invites(m);
    m->invites_open = 1;
    m->invites_loading = 1;
}

void oca_model_weblist_begin(oca_model *m, uint64_t channel_id) {
    oca_model_close_weblist(m);     /* drop any prior list */
    m->weblist_open = 1;
    m->weblist_channel = channel_id;
    m->webhook_token[0] = '\0';    /* clear any prior shown-once token */
    m->webhook_new_id = 0;
}

void oca_model_set_prefs_open(oca_model *m, int open) {
    m->prefs_open = open ? 1 : 0;
}

void oca_model_close_thread(oca_model *m) {
    for (size_t i = 0; i < m->n_thread_msgs; i++) msg_free(&m->thread_msgs[i]);
    free(m->thread_msgs);
    m->thread_msgs = NULL;
    m->n_thread_msgs = m->cap_thread_msgs = 0;
    m->thread_open = 0;
    m->thread_parent = m->thread_channel = 0;
    /* Cleared here as well as by the terminator, because a thread can be closed
     * before its replay arrives — or instead of it, if the request failed. A
     * flag that only ever cleared on success would silence every later toast. */
    m->thread_replay = 0;
}

void oca_model_open_thread(oca_model *m, uint64_t channel_id, uint64_t parent_id) {
    oca_model_close_thread(m);      /* drop any prior thread's replies */
    m->thread_open = 1;
    m->thread_channel = channel_id;
    m->thread_parent = parent_id;
    /* A LIST_THREAD goes out with this, and its replies come back as ordinary
     * THREAD_REPLY frames. They are history, and history does not toast. */
    m->thread_replay = 1;
}

/* Append a thread reply, stealing ownership of `*body` (NULL on success). */
static void thread_append(oca_model *m, uint64_t message_id, uint64_t author_id,
                          uint64_t server_time, char **body) {
    for (size_t i = 0; i < m->n_thread_msgs; i++)
        if (m->thread_msgs[i].message_id == message_id) return;   /* dedup */
    if (m->n_thread_msgs == m->cap_thread_msgs) {
        size_t cap = m->cap_thread_msgs ? m->cap_thread_msgs * 2 : 16;
        oca_msg *nm = realloc(m->thread_msgs, cap * sizeof *nm);
        if (!nm) return;
        m->thread_msgs = nm; m->cap_thread_msgs = cap;
    }
    oca_msg *msg = &m->thread_msgs[m->n_thread_msgs++];
    memset(msg, 0, sizeof *msg);
    msg->body = *body;
    msg->author_id = author_id;
    msg->message_id = message_id;
    msg->server_time = server_time;
    *body = NULL;
}

/* Append a search hit, stealing ownership of `*snippet` (NULL on success). */
static void search_append(oca_model *m, uint64_t message_id, uint64_t channel_id,
                          uint64_t author_id, uint64_t server_time, uint8_t action, int64_t rank,
                          char **snippet) {
    for (size_t i = 0; i < m->n_search; i++)
        if (m->search_results[i].message_id == message_id) return;   /* dedup */
    if (m->n_search == m->cap_search) {
        size_t cap = m->cap_search ? m->cap_search * 2 : 16;
        oca_search_result *ns = realloc(m->search_results, cap * sizeof *ns);
        if (!ns) return;
        m->search_results = ns; m->cap_search = cap;
    }
    oca_search_result *sr = &m->search_results[m->n_search++];
    sr->message_id = message_id; sr->channel_id = channel_id;
    sr->author_id = author_id; sr->server_time = server_time;
    sr->action = action;
    sr->rank = rank;
    sr->snippet = *snippet; *snippet = NULL;
}

/* Append one reactor (user_id + emoji) to the open who-reacted list. */
static void reactor_append(oca_model *m, uint64_t user_id, const char *emoji) {
    if (m->n_reactors == m->cap_reactors) {
        size_t cap = m->cap_reactors ? m->cap_reactors * 2 : 16;
        oca_reactor_row *nr = realloc(m->reactors, cap * sizeof *nr);
        if (!nr) return;
        m->reactors = nr; m->cap_reactors = cap;
    }
    oca_reactor_row *r = &m->reactors[m->n_reactors++];
    r->user_id = user_id;
    snprintf(r->emoji, sizeof r->emoji, "%s", emoji ? emoji : "");
}

/* Upsert one webhook (id + label + disabled) into the open webhook list. */
static void webhook_upsert(oca_model *m, uint64_t webhook_id, const char *label, uint8_t disabled) {
    for (size_t i = 0; i < m->n_webhooks; i++)
        if (m->webhooks[i].webhook_id == webhook_id) {
            snprintf(m->webhooks[i].label, sizeof m->webhooks[i].label, "%s", label ? label : "");
            m->webhooks[i].disabled = disabled; return;
        }
    if (m->n_webhooks == m->cap_webhooks) {
        size_t cap = m->cap_webhooks ? m->cap_webhooks * 2 : 16;
        oca_webhook_view *nw = realloc(m->webhooks, cap * sizeof *nw);
        if (!nw) return;
        m->webhooks = nw; m->cap_webhooks = cap;
    }
    oca_webhook_view *w = &m->webhooks[m->n_webhooks++];
    w->webhook_id = webhook_id;
    w->disabled = disabled;
    snprintf(w->label, sizeof w->label, "%s", label ? label : "");
}

/* Drop a webhook from the open list by id (a WEBHOOK_DELETED ack). */
static void webhook_remove(oca_model *m, uint64_t webhook_id) {
    for (size_t i = 0; i < m->n_webhooks; i++)
        if (m->webhooks[i].webhook_id == webhook_id) {
            m->webhooks[i] = m->webhooks[--m->n_webhooks];
            return;
        }
}

/* Raise a message's thread reply count, finding it in any channel (message ids
 * are globally unique, and THREAD_META carries no channel_id). */
static void bump_reply_count(oca_model *m, uint64_t message_id, uint32_t count) {
    for (size_t ci = 0; ci < m->n_channels; ci++)
        for (size_t i = 0; i < m->channels[ci].n_msgs; i++)
            if (m->channels[ci].msgs[i].message_id == message_id) {
                if (count > m->channels[ci].msgs[i].reply_count)
                    m->channels[ci].msgs[i].reply_count = count;
                return;
            }
}

/* A THREAD_META: the parent's count, last reply and repliers (REQ-060), taken
 * as they stand unless they are older than what the model holds. A backfill's
 * frame can arrive after a live one; a reply only ever adds to the count or
 * moves the last reply on, and a delete leaves both as they are, so a frame
 * with a lower count or an earlier last reply is the stale one. */
static void set_thread_meta(oca_model *m, const oca_ev *e) {
    for (size_t ci = 0; ci < m->n_channels; ci++)
        for (size_t i = 0; i < m->channels[ci].n_msgs; i++) {
            oca_msg *msg = &m->channels[ci].msgs[i];
            if (msg->message_id != e->message_id) continue;
            if (e->count < msg->reply_count ||
                (e->count == msg->reply_count && e->server_time < msg->last_reply_at)) return;
            msg->reply_count = e->count;
            msg->last_reply_at = e->server_time;
            msg->n_repliers = e->n_repliers > OCW_THREAD_REPLIERS_MAX ? OCW_THREAD_REPLIERS_MAX : e->n_repliers;
            memcpy(msg->repliers, e->repliers, sizeof msg->repliers);
            return;
        }
}

/* Append an attachment to a message, deduped by id. Frees nothing; the caller
 * owns the source strings (copied in). */
static void attach_fill(oca_attachment *a, const oca_ev *e);
static void msg_add_attach(oca_msg *msg, const oca_ev *e) {
    uint64_t id = e->parent_id;
    for (uint8_t i = 0; i < msg->n_attach; i++)
        if (msg->attach[i].id == id) return;   /* dedup (backfill re-delivery) */
    if (msg->n_attach >= OCW_MAX_ATTACH) return;
    if (msg->n_attach == msg->cap_attach) {
        uint8_t cap = msg->cap_attach ? (uint8_t)(msg->cap_attach * 2) : 2;
        oca_attachment *na = realloc(msg->attach, (size_t)cap * sizeof *na);
        if (!na) return;
        msg->attach = na; msg->cap_attach = cap;
    }
    attach_fill(&msg->attach[msg->n_attach++], e);
}

/* A snippet edited (REQ-226): the attachment `e->attach_id` on message
 * `e->message_id` becomes the one `e` describes, wherever it is held. */
static void snippet_replace(oca_model *m, const oca_ev *e) {
    oca_msg *found[2] = { NULL, NULL };
    for (size_t ci = 0; ci < m->n_channels && !found[0]; ci++)
        for (size_t i = 0; i < m->channels[ci].n_msgs; i++)
            if (m->channels[ci].msgs[i].message_id == e->message_id) { found[0] = &m->channels[ci].msgs[i]; break; }
    for (size_t i = 0; i < m->n_thread_msgs; i++)
        if (m->thread_msgs[i].message_id == e->message_id) { found[1] = &m->thread_msgs[i]; break; }
    for (int k = 0; k < 2; k++)
        for (uint8_t i = 0; found[k] && i < found[k]->n_attach; i++)
            if (found[k]->attach[i].id == e->attach_id) { attach_fill(&found[k]->attach[i], e); break; }
}

static void attach_fill(oca_attachment *a, const oca_ev *e) {
    uint64_t id = e->parent_id;
    a->id = id; a->size = e->server_time; a->reclaimed = e->status;
    snprintf(a->filename, sizeof a->filename, "%s", e->body ? e->body : "");
    snprintf(a->mime, sizeof a->mime, "%s", e->author_name);
    a->media_kind = e->media_kind;
    a->duration_ms = e->duration_ms;
    a->width = e->media_w; a->height = e->media_h;
    a->poster_id = e->poster_id;
    a->transcript_id = e->transcript_id;
    /* A snippet's (REQ-226): the title in the spare heap slot, the language in
     * the short one. */
    snprintf(a->title, sizeof a->title, "%s", (e->media_kind == OCW_MEDIA_SNIPPET && e->topic) ? e->topic : "");
    snprintf(a->language, sizeof a->language, "%.*s", (int)(sizeof a->language - 1),
             e->media_kind == OCW_MEDIA_SNIPPET ? e->emoji : "");
    /* An image's description rides in the same spare slot: an image is never a snippet. */
    snprintf(a->alt, sizeof a->alt, "%s",
             (strncmp(a->mime, "image/", 6) == 0 && e->media_kind != OCW_MEDIA_SNIPPET && e->topic) ? e->topic : "");
    a->edited_at = e->media_kind == OCW_MEDIA_SNIPPET ? e->edited_at : 0;
}

/* ALT_TEXT: an image's description changed, wherever its message is loaded. */
static void msg_set_alt(oca_msg *msg, const oca_ev *e) {
    for (uint8_t i = 0; i < msg->n_attach; i++)
        if (msg->attach[i].id == e->parent_id)
            snprintf(msg->attach[i].alt, sizeof msg->attach[i].alt, "%s", e->body ? e->body : "");
}

/* Attach an attachment to the message with `message_id`, searching every channel
 * buffer and the open thread's replies (message ids are globally unique). */
/* Keep a transfer's latest notice under its tag. Slots are in order of first
 * notice, so a full table gives up its oldest finished transfer, and only when
 * every one is still running, its oldest. */
static void note_xfer(oca_model *m, const oca_ev *e) {
    if (!e->xfer_tag) return;
    size_t n = sizeof m->xfers / sizeof m->xfers[0], i;
    for (i = 0; i < n && m->xfers[i].tag && m->xfers[i].tag != e->xfer_tag; i++) {}
    if (i == n) {
        size_t gone = 0;
        while (gone < n && m->xfers[gone].phase == 0) gone++;
        if (gone == n) gone = 0;
        memmove(&m->xfers[gone], &m->xfers[gone + 1], (n - gone - 1) * sizeof m->xfers[0]);
        i = n - 1;
    }
    oca_xfer_state *x = &m->xfers[i];
    x->tag = e->xfer_tag;
    x->done = e->xfer_done;
    x->total = e->xfer_total;
    x->phase = e->op;
    x->file = e->xfer_file;
}

const oca_xfer_state *oca_model_xfer(const oca_model *m, uint64_t tag) {
    if (!m || !tag) return NULL;
    for (size_t i = 0; i < sizeof m->xfers / sizeof m->xfers[0] && m->xfers[i].tag; i++)
        if (m->xfers[i].tag == tag) return &m->xfers[i];
    return NULL;
}

static void attach_to_msg(oca_model *m, const oca_ev *e) {
    uint64_t message_id = e->message_id;
    for (size_t ci = 0; ci < m->n_channels; ci++)
        for (size_t i = 0; i < m->channels[ci].n_msgs; i++)
            if (m->channels[ci].msgs[i].message_id == message_id) {
                msg_add_attach(&m->channels[ci].msgs[i], e);
                /* A message that is only a file previews as the file: without
                 * this a video message sent with no caption left the sidebar
                 * row blank (REQ-165). */
                oca_channel *c = &m->channels[ci];
                const oca_msg *msg = &c->msgs[i];
                if ((!msg->body || !msg->body[0]) && msg->n_attach == 1 &&
                    msg->message_id >= c->high_water && c->preview_author == msg->author_id)
                    oca_model_msg_preview(m, msg, c->preview, sizeof c->preview);
                return;
            }
    for (size_t i = 0; i < m->n_thread_msgs; i++)
        if (m->thread_msgs[i].message_id == message_id) {
            msg_add_attach(&m->thread_msgs[i], e);
            return;
        }
}

/* Record that `user_id` is typing in `channel_id` now, pruning stale marks. */
/* A typing mark: who, where, and in which thread (0 the main scroll, REQ-121).
 * One mark per person per conversation -- someone types in one place at a time,
 * so a mark from them elsewhere in it moves it there. */
static void typing_touch(oca_model *m, uint64_t channel_id, uint64_t user_id, uint64_t thread_root) {
    long long now = (long long)model_time();
    size_t w = 0, found = (size_t)-1;
    for (size_t i = 0; i < m->n_typing; i++) {
        if (now - m->typing[i].seen > TYPING_TIMEOUT) continue;   /* drop expired */
        if (m->typing[i].channel_id == channel_id && m->typing[i].user_id == user_id) found = w;
        m->typing[w++] = m->typing[i];
    }
    m->n_typing = w;
    if (found != (size_t)-1) { m->typing[found].seen = now; m->typing[found].thread_root = thread_root; return; }
    if (m->n_typing == m->cap_typing) {
        size_t cap = m->cap_typing ? m->cap_typing * 2 : 8;
        oca_typing_row *nt = realloc(m->typing, cap * sizeof *nt);
        if (!nt) return;
        m->typing = nt; m->cap_typing = cap;
    }
    m->typing[m->n_typing].channel_id = channel_id;
    m->typing[m->n_typing].user_id = user_id;
    m->typing[m->n_typing].thread_root = thread_root;
    m->typing[m->n_typing].seen = now;
    m->n_typing++;
}

size_t oca_model_typing(const oca_model *m, uint64_t channel_id, uint64_t thread_root, uint64_t exclude,
                       uint64_t *out, size_t cap) {
    long long now = (long long)model_time();
    size_t n = 0;
    for (size_t i = 0; i < m->n_typing && n < cap; i++) {
        if (m->typing[i].channel_id != channel_id) continue;
        if (m->typing[i].thread_root != thread_root) continue;   /* that thread, or the main scroll */
        if (m->typing[i].user_id == exclude) continue;
        if (now - m->typing[i].seen > TYPING_TIMEOUT) continue;
        out[n++] = m->typing[i].user_id;
    }
    return n;
}

/* --- user groups (REQ-307-309) --------------------------------------------- */

const oca_group_view *oca_model_group(const oca_model *m, uint64_t group_id) {
    for (size_t i = 0; m && i < m->n_groups; i++) if (m->groups[i]->id == group_id) return m->groups[i];
    return NULL;
}

/* ASCII without case: a handle is ASCII (REQ-307). */
static int handle_eq(const char *a, const char *b) {
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return *a == *b;
}

const oca_group_view *oca_model_group_by_handle(const oca_model *m, const char *handle) {
    for (size_t i = 0; m && handle && i < m->n_groups; i++)
        if (handle_eq(m->groups[i]->handle, handle)) return m->groups[i];
    return NULL;
}

int oca_model_in_group(const oca_group_view *g, uint64_t user_id) {
    for (uint16_t i = 0; g && i < g->n_members; i++) if (g->members[i] == user_id) return 1;
    return 0;
}

int oca_model_only_via_group(const oca_model *m, uint64_t channel_id, uint64_t user_id) {
    if (!m || channel_id != m->chanmem_channel) return 0;
    for (size_t i = 0; i < m->n_chanmem_via; i++) if (m->chanmem_via[i] == user_id) return 1;
    return 0;
}

uint64_t oca_model_via_group(const oca_model *m, uint64_t channel_id, uint64_t user_id) {
    if (!oca_model_only_via_group(m, channel_id, user_id)) return 0;
    const oca_channel *c = oca_model_channel((oca_model *)m, channel_id);
    for (uint16_t i = 0; c && i < c->n_groups; i++)
        if (oca_model_in_group(oca_model_group(m, c->groups[i]), user_id)) return c->groups[i];
    return 0;
}

/* ASCII case-insensitive equality: names and handles are ASCII (mention.h). */
static int name_eq(const char *a, const char *b) {
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return *a == *b;
}

/* A broadcast mention (@here, @channel, @everyone) counts as the daemon stored
 * it (REQ-221): whether the workspace let its author notify a channel that
 * large is the daemon's to say, and it says so on every message frame. Judged
 * here instead, it was judged from the one member list a client may have
 * loaded, and every other channel was guessed large. The body is the current
 * one and the flag the send's, so a broadcast an edit removed counts no more,
 * and one a later edit puts back counts again where the send stored it. */
int oca_model_mentions_me_in(const oca_model *m, uint8_t broadcast_stored,
                            const char *body, size_t len) {
    if (!m || !body) return 0;
    oct_mention mm[OCT_MENTION_MAX];
    size_t n = oct_mention_scan(body, len, mm, OCT_MENTION_MAX), bc = 0;
    if (n > OCT_MENTION_MAX) n = OCT_MENTION_MAX;
    const char *me = oca_model_user_name(m, m->user_id);
    for (size_t i = 0; i < n; i++) {
        /* A mention inside a spoiler notifies nobody (MARKDOWN.md §1d). */
        if (oct_rt_in_spoiler(body, len, mm[i].start)) continue;
        if (mm[i].kind != OCT_MENTION_USER) { bc = 1; continue; }
        /* The id form (<@U42>) names whoever the id is; its label is no name. */
        if (mm[i].user_id) { if (m->user_id && mm[i].user_id == m->user_id) return 1; continue; }
        if (me && me[0] && name_eq(mm[i].name, me)) return 1;
        for (size_t k = 0; k < m->n_groups; k++)
            if (oca_model_in_group(m->groups[k], m->user_id) && name_eq(mm[i].name, m->groups[k]->handle))
                return 1;
    }
    return bc && broadcast_stored;
}

int oca_model_mentions_me(const oca_model *m, const char *body, size_t len) {
    if (!m || !body) return 0;
    /* Any broadcast counts here, as oct_mention_targets counts one; what is in a
     * spoiler counts for nothing (MARKDOWN.md §1d). */
    return oca_model_mentions_me_in(m, 1, body, len);
}

/* The roster's name for an id-form mention, or NULL for an id it lacks. */
static const char *mention_roster_name(void *ctx, uint64_t user_id) {
    const oca_model *m = ctx;
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == user_id) return m->users[i].name[0] ? m->users[i].name : NULL;
    return NULL;
}

char *oca_model_mention_display(const oca_model *m, const char *body, size_t len) {
    if (!m || !body) return NULL;
    return oct_mention_display(body, len, mention_roster_name, (void *)m);
}

/* Take a GROUP event's group into the model, replacing the one with its id. */
static void group_upsert(oca_model *m, oca_ev *e) {
    oca_group_view *g = e->group;
    if (!g) return;
    for (size_t i = 0; i < m->n_groups; i++)
        if (m->groups[i]->id == g->id) {
            free(m->groups[i]);
            m->groups[i] = g; m->group_gen[i] = m->groups_gen;
            e->group = NULL;
            return;
        }
    if (m->n_groups == m->cap_groups) {
        size_t cap = m->cap_groups ? m->cap_groups * 2 : 16;
        oca_group_view **ng = realloc(m->groups, cap * sizeof *ng);
        if (!ng) return;
        m->groups = ng;
        uint64_t *gg = realloc(m->group_gen, cap * sizeof *gg);
        if (!gg) return;
        m->group_gen = gg;
        m->cap_groups = cap;
    }
    m->groups[m->n_groups] = g;
    m->group_gen[m->n_groups++] = m->groups_gen;
    e->group = NULL;
}

/* A group is gone: out of the list, and out of every channel that had it. */
static void group_drop(oca_model *m, uint64_t group_id) {
    for (size_t i = 0; i < m->n_groups; i++)
        if (m->groups[i]->id == group_id) {
            free(m->groups[i]);
            m->groups[i] = m->groups[m->n_groups - 1];
            m->group_gen[i] = m->group_gen[m->n_groups - 1];
            m->n_groups--;
            break;
        }
    for (size_t c = 0; c < m->n_channels; c++) {
        oca_channel *ch = &m->channels[c];
        for (uint16_t k = 0; k < ch->n_groups; k++)
            if (ch->groups[k] == group_id) { ch->groups[k] = ch->groups[--ch->n_groups]; break; }
    }
}

int oca_model_is_search_channel(oca_model *m, uint64_t channel_id) {
    const oca_channel *ch = m ? oca_model_channel(m, channel_id) : NULL;
    return ch && ch->kind == OCW_CHANNEL_KIND_SEARCH;
}

oca_channel *oca_model_channel(oca_model *m, uint64_t channel_id) {
    for (size_t i = 0; i < m->n_channels; i++)
        if (m->channels[i].channel_id == channel_id) return &m->channels[i];
    return NULL;
}

int oca_audio_pref_check(uint32_t pref, const uint32_t *present, int n, uint32_t selected) {
    if (!pref) return OCA_APREF_NONE;
    int here = 0;
    for (int i = 0; present && i < n && !here; i++) here = present[i] == pref;
    if (!here) return OCA_APREF_ABSENT;
    return selected == pref ? OCA_APREF_OK : OCA_APREF_NOT_SELECTED;
}
uint64_t oca_read_upto(const uint64_t *visible, size_t n, uint64_t current) {
    uint64_t hi = current;
    for (size_t i = 0; visible && i < n; i++) if (visible[i] > hi) hi = visible[i];
    return hi;
}

int oca_auto_status_call(int joined, const char *own_emoji, const char *own_text, int setting_on, int auto_set) {
    int has_own = (own_emoji && own_emoji[0]) || (own_text && own_text[0]);
    if (joined) return setting_on && !has_own ? OCA_AUTO_STATUS_SET : OCA_AUTO_STATUS_NONE;
    /* Leaving: only the one this client set, and only if it is still that. */
    if (auto_set && own_text && !strcmp(own_text, OCA_AUTO_STATUS_TEXT)) return OCA_AUTO_STATUS_CLEAR;
    return OCA_AUTO_STATUS_NONE;
}

int oca_idle_presence(uint64_t idle_ms, unsigned setting_min, int manual_away, int auto_away) {
    if (manual_away) return OCA_IDLE_NONE;                 /* theirs: never overridden */
    int over = setting_min && idle_ms >= (uint64_t)setting_min * 60000u;
    if (over && !auto_away) return OCA_IDLE_AWAY;
    if (!over && auto_away) return OCA_IDLE_ONLINE;         /* input, or turned off */
    return OCA_IDLE_NONE;
}

void oca_model_mark_read(oca_model *m, uint64_t channel_id) {
    oca_channel *c = oca_model_channel(m, channel_id);
    if (!c) return;
    c->read_marker = c->high_water;
    c->unread = 0;
    c->priority_unread = 0;
}

void oca_model_badge(const oca_model *m, const oca_channel *c, int *count, int *dot) {
    (void)m;
    int n = 0, d = 0;
    if (c && !c->muted && c->unread > 0) {
        n = c->kind == OCW_CHANNEL_KIND_DM ? c->unread : c->priority_unread;
        d = n == 0;
    }
    if (count) *count = n;
    if (dot) *dot = d;
}

/* Mark unread (REQ-235): put this user's position in `channel_id` at
 * `message_id`, backwards as readily as forwards, and count again what lies past
 * it -- the loaded messages from others that would have notified, by the rule
 * the live count and the daemon's use. History is loaded newest-first and
 * contiguous, so everything after a message on screen is in hand. */
void oca_model_set_read_marker(oca_model *m, uint64_t channel_id, uint64_t message_id) {
    oca_channel *c = oca_model_channel(m, channel_id);
    if (!c) return;
    c->read_marker = message_id;
    int n = 0, pri = 0;
    for (size_t i = 0; i < c->n_msgs; i++) {
        const oca_msg *msg = &c->msgs[i];
        if (msg->message_id <= message_id || msg->deleted) continue;
        int men = 0, kw = 0;
        if (msg->body) {
            size_t blen = strlen(msg->body);
            men = oca_model_mentions_me_in(m, msg->broadcast_stored, msg->body, blen);
            kw  = oca_model_keyword_hit(m, msg->body, blen, NULL, NULL);
        }
        int vip = oca_model_is_priority(m, msg->author_id);
        if (oct_notify_decide(msg->author_id == m->user_id || oca_model_is_workspace_sender(m, msg->author_id),
                             c->muted, oca_model_is_muted_user(m, msg->author_id), vip, c->notify_level,
                             men, kw, 0, 0, 0)) {
            n++;
            if (men || kw || vip) pri++;
        }
    }
    c->unread = n;
    c->priority_unread = pri;
    c->srv_unread = (uint32_t)n;
}

static oca_channel *channel_ensure(oca_model *m, uint64_t channel_id) {
    oca_channel *c = oca_model_channel(m, channel_id);
    if (c) return c;
    if (m->n_channels == m->cap_channels) {
        size_t cap = m->cap_channels ? m->cap_channels * 2 : 8;
        oca_channel *nc = realloc(m->channels, cap * sizeof *nc);
        if (!nc) return NULL;
        m->channels = nc;
        m->cap_channels = cap;
    }
    c = &m->channels[m->n_channels++];
    memset(c, 0, sizeof *c);
    c->channel_id = channel_id;
    /* A channel that appears mid-session starts at the user's GLOBAL default
     * (REQ-134), not at the zero memset leaves — which is OCW_NOTIFY_ALL, the
     * one level the user may have explicitly turned off everywhere. The
     * NOTIFY_PREFS sync seeds every channel it knows about; a channel created
     * after it arrived was getting ALL, so "only when mentioned" held until
     * somebody made a new channel and then stopped holding there. */
    c->notify_level = m->notify_default;
    return c;
}

/* Append a message, stealing ownership of `*body` (set to NULL on success).
 * Returns 1 if a message was appended, 0 if it was a dedup/alloc no-op. */
static int channel_append(oca_channel *c, uint64_t author_id, const char *author_name,
                          uint64_t message_id, uint64_t server_time, uint8_t kind,
                          uint8_t broadcast_stored, char **body) {
    /* Dedup on the per-channel high-water mark (ARCH-45). message_id 0 means the
     * server did not assign one (shouldn't happen for a BROADCAST) — keep it.
     *
     * An id at or below the mark is USUALLY a redelivery, but it is also what a
     * backwards history page looks like. So instead of rejecting it
     * outright, check whether we actually hold it: if not, it is older history
     * and belongs at its sorted position. Rejecting on the mark alone silently
     * discarded every paged-in message. */
    int older = (message_id && message_id <= c->high_water);
    if (older) {
        for (size_t i = 0; i < c->n_msgs; i++)
            if (c->msgs[i].message_id == message_id) return 0;   /* genuine redelivery */
    }
    if (c->n_msgs == c->cap_msgs) {
        size_t cap = c->cap_msgs ? c->cap_msgs * 2 : 32;
        oca_msg *nm = realloc(c->msgs, cap * sizeof *nm);
        if (!nm) return 0;
        c->msgs = nm;
        c->cap_msgs = cap;
    }
    /* Keep the array ordered by id: the renderer walks it as the transcript, and
     * grouping/date dividers assume ascending time. */
    size_t at = c->n_msgs;
    if (older) {
        while (at > 0 && c->msgs[at - 1].message_id > message_id) at--;
        memmove(&c->msgs[at + 1], &c->msgs[at], (c->n_msgs - at) * sizeof *c->msgs);
    }
    c->n_msgs++;
    oca_msg *msg = &c->msgs[at];
    memset(msg, 0, sizeof *msg);   /* clear reactions et al. before we populate */
    msg->body = *body;
    snprintf(msg->author_name, sizeof msg->author_name, "%s", author_name ? author_name : "");
    msg->author_id = author_id;
    msg->message_id = message_id;
    msg->server_time = server_time;
    msg->kind = kind;
    msg->broadcast_stored = broadcast_stored;   /* REQ-221 */
    *body = NULL;
    if (message_id > c->high_water) c->high_water = message_id;
    return 1;
}

static void presence_set(oca_model *m, uint64_t user_id, uint8_t status, int dnd) {
    for (size_t i = 0; i < m->n_presence; i++) {
        if (m->presence[i].user_id == user_id) {
            m->presence[i].status = status;
            m->presence[i].dnd = (uint8_t)(dnd ? 1 : 0);
            return;
        }
    }
    if (m->n_presence == m->cap_presence) {
        size_t cap = m->cap_presence ? m->cap_presence * 2 : 16;
        oca_presence_row *np = realloc(m->presence, cap * sizeof *np);
        if (!np) return;
        m->presence = np;
        m->cap_presence = cap;
    }
    m->presence[m->n_presence].user_id = user_id;
    m->presence[m->n_presence].status = status;
    m->presence[m->n_presence].dnd = (uint8_t)(dnd ? 1 : 0);
    m->n_presence++;
}

void oca_model_note_presence(oca_model *m, uint64_t user_id, uint8_t status) {
    /* Our own presence, which the server does not echo — it says nothing about
     * a pause, so the flag we already hold is kept rather than cleared. */
    presence_set(m, user_id, status, oca_model_dnd_of(m, user_id));
}

int oca_model_dnd_of(const oca_model *m, uint64_t user_id) {
    for (size_t i = 0; i < m->n_presence; i++)
        if (m->presence[i].user_id == user_id) return m->presence[i].dnd ? 1 : 0;
    return 0;
}

int oca_model_snoozed(const oca_model *m) {
    return m && m->snooze_until_ms != 0;
}

int oca_model_keyword_hit(const oca_model *m, const char *body, size_t len,
                         size_t *span_start, size_t *span_len) {
    if (!m || !body || !len) return 0;
    for (uint8_t i = 0; i < m->n_kw_terms; i++)
        if (oct_rt_keyword_match(body, len, m->kw_terms[i], span_start, span_len)) return 1;
    return 0;
}

int oca_model_is_priority(const oca_model *m, uint64_t user_id) {
    if (!m || !user_id) return 0;
    for (uint8_t i = 0; i < m->n_pri_people; i++)
        if (m->pri_people[i] == user_id) return 1;
    return 0;
}

int oca_model_search_excluded(const oca_model *m, uint64_t channel_id) {
    for (uint16_t i = 0; m && i < m->n_search_excluded; i++) if (m->search_excluded[i] == channel_id) return 1;
    return 0;
}

int oca_model_is_muted_user(const oca_model *m, uint64_t user_id) {
    if (!m || !user_id) return 0;
    for (uint16_t i = 0; i < m->n_muted_users; i++)
        if (m->muted_users[i] == user_id) return 1;
    return 0;
}

int oca_model_is_blocked(const oca_model *m, uint64_t user_id) {
    if (!m || !user_id) return 0;
    for (uint16_t i = 0; i < m->n_blocks; i++)
        if (m->blocks[i] == user_id) return 1;
    return 0;
}

uint64_t oca_model_notify_mark(const oca_channel *c, uint64_t since_id, uint64_t listed_at) {
    if (!c || !listed_at) return since_id;
    for (size_t i = 0; i < c->n_msgs; i++)
        if (c->msgs[i].message_id > since_id && c->msgs[i].server_time && c->msgs[i].server_time <= listed_at)
            since_id = c->msgs[i].message_id;
    return since_id;
}

const oca_msg *oca_model_notify_scan(const oca_model *m, const oca_channel *c,
                                   uint64_t since_id, int quiet, int paused,
                                   int *mentioned, int *keyword_hit, int *vip) {
    if (mentioned)   *mentioned   = 0;
    if (keyword_hit) *keyword_hit = 0;
    if (vip)         *vip         = 0;
    if (!m || !c) return NULL;

    const oca_msg *pick = NULL;
    for (size_t i = 0; i < c->n_msgs; i++) {
        const oca_msg *msg = &c->msgs[i];
        if (msg->message_id <= since_id) continue;   /* already accounted for */
        if (msg->deleted) continue;
        /* Your own words are not news. The evaluator would answer the same
         * way; it is a filter here because a message of yours must not become
         * the subject of somebody else's notification either. */
        if (msg->author_id == m->user_id) continue;
        /* A missed call (REQ-304) never notifies: the invitation already did. */
        if (msg->kind != OCW_MSG_KIND_MESSAGE) continue;

        int men = 0, kw = 0;
        if (msg->body) {
            size_t blen = strlen(msg->body);
            men = oca_model_mentions_me_in(m, msg->broadcast_stored, msg->body, blen);
            kw  = oca_model_keyword_hit(m, msg->body, blen, NULL, NULL);
        }
        int is_vip = oca_model_is_priority(m, msg->author_id);
        /* A reply also posted here (REQ-062) that was queued as a thread
         * notice has had its notification: oca_model_thread_notify_take answers
         * it. One that was not is a channel message like any other. */
        if (msg->thread_noticed) continue;
        /* thread_reply is 0: this watches a channel's main scroll, where only a
         * reply also posted to it appears, and is judged as a message there.
         * Other replies are answered by oca_model_thread_notify_take. */
        if (!oct_notify_decide(oca_model_is_workspace_sender(m, msg->author_id), c->muted,
                              oca_model_is_muted_user(m, msg->author_id), is_vip,
                              c->notify_level, men, kw, 0, quiet, paused)) continue;

        pick = msg;                      /* ascending ids: the newest wins */
        if (mentioned)   *mentioned   |= men;
        if (keyword_hit) *keyword_hit |= kw;
        if (vip)         *vip         |= is_vip;
    }
    return pick;
}

/* Remember a live reply that might deserve a toast. Called as the reply
 * arrives, because this is the only moment its body exists: unless its thread
 * happens to be open, the model keeps nothing of a reply but a count on the
 * parent. The mention and keyword scans therefore run here, against the whole
 * body, and only the excerpt is kept. */
static void notice_push(oca_model *m, const oca_ev *e) {
    if (m->n_notices == OCA_MAX_THREAD_NOTICES) {
        /* Full: drop the oldest. A toast for something that just happened is
         * worth more than one for the message before it. */
        memmove(&m->notices[0], &m->notices[1],
                (OCA_MAX_THREAD_NOTICES - 1) * sizeof m->notices[0]);
        m->n_notices--;
    }
    oca_thread_notice *n = &m->notices[m->n_notices++];
    memset(n, 0, sizeof *n);
    n->channel_id = e->channel_id;
    n->message_id = e->message_id;
    n->parent_id  = e->parent_id;
    n->author_id  = e->author_id;
    if (e->body) {
        size_t blen = strlen(e->body);
        n->mentioned   = (uint8_t)(oca_model_mentions_me_in(m, e->broadcast_stored, e->body, blen) != 0);
        n->keyword_hit = (uint8_t)(oca_model_keyword_hit(m, e->body, blen, NULL, NULL) != 0);
        /* An action keeps its action text, flagged, for "<name> <text>"
         * (REQ-058); the net thread paired it with the reply before this. */
        int act = e->action_known && e->action && e->action_len &&
                  e->action_start <= blen && e->action_len <= blen - e->action_start;
        n->action = (uint8_t)act;
        preview_set(m, n->body, sizeof n->body, act ? e->body + e->action_start : e->body);
    }
}

/* A message arrives in a channel's main scroll: a BROADCAST, or a thread reply
 * also posted there (REQ-062). Takes `*body`. Keeps the preview, appends it,
 * and counts it toward unread and the listening queue, the same rule for both.
 * `parent_id` is the reply's thread (0 for a top-level message), and
 * `thread_noticed` says it was already queued as a thread notice, so the
 * channel's notification scan does not raise it a second time. */
static void message_arrived(oca_model *m, oca_ev *e, char **body, uint64_t parent_id, int thread_noticed) {
    oca_channel *c = channel_ensure(m, e->channel_id);
    /* Keep the list preview live. Taken BEFORE channel_append, which takes
     * ownership of the body — after it, *body is gone. Only for messages
     * newer than what we last previewed, so a backfill replaying older
     * history cannot rewind the sidebar to an old line. An encrypted DM's
     * row has none: what was said in it shows in it, and nowhere else. */
    if (c && !c->e2e && *body && e->message_id >= c->high_water) {
        /* An action previews as its action text, flagged, read beside its
         * author (REQ-058); the net thread paired the two before this. */
        size_t blen = strlen(*body);
        int act = e->action_known && e->action && e->action_len &&
                  e->action_start <= blen && e->action_len <= blen - e->action_start;
        preview_set(m, c->preview, sizeof c->preview, act ? *body + e->action_start : *body);
        c->preview_author = e->author_id;
        c->preview_action = (uint8_t)act;
    }
    /* The conversation's time, live: the lists order by it and show it, and a
     * message that came after the list was sent is newer than what it said. */
    if (c && e->server_time > c->last_message_at) c->last_message_at = e->server_time;
    /* A new message opens a closed conversation again (the daemon has too). */
    if (c && c->closed && e->message_id >= c->high_water) c->closed = 0;
    if (c && channel_append(c, e->author_id, e->author_name, e->message_id, e->server_time,
                            e->msg_kind, e->broadcast_stored, body)) {
        msg_set_action(&c->msgs[c->n_msgs - 1], e);
        c->msgs[c->n_msgs - 1].call_id = e->call_id;
        /* "via <client>" (AUTH.md §8.13): on the message by its id, wherever
         * in the scroll an older page put it. */
        for (size_t k = c->n_msgs; k-- > 0;)
            if (c->msgs[k].message_id == e->message_id) {
                snprintf(c->msgs[k].via, sizeof c->msgs[k].via, "%s", e->via);
                snprintf(c->msgs[k].author_icon, sizeof c->msgs[k].author_icon, "%s", e->author_icon);
                c->msgs[k].parent_id = parent_id;          /* REQ-062 */
                c->msgs[k].thread_noticed = (uint8_t)(thread_noticed ? 1 : 0);
                break;
            }
        /* A badge counts what WOULD HAVE NOTIFIED, with the schedule and
         * the pause left out — they say when to interrupt you, not whether
         * a message mattered, and a badge that emptied itself overnight
         * would hide the morning's backlog. The daemon counts the same
         * thing the same way, which is what makes the seeded count and this
         * one the same number rather than two plausible ones.
         *
         * Asked of the evaluator rather than restated: the message is in
         * hand, so there is no reason to guess at what it would have said.
         * Own messages are excluded by `own`, not by a second test. */
        const oca_msg *msg = &c->msgs[c->n_msgs - 1];
        int men = 0, kw = 0;
        if (msg->body) {
            size_t blen = strlen(msg->body);
            men = oca_model_mentions_me_in(m, msg->broadcast_stored, msg->body, blen);
            kw  = oca_model_keyword_hit(m, msg->body, blen, NULL, NULL);
        }
        int vip = oca_model_is_priority(m, e->author_id);
        if (e->message_id > c->read_marker &&
            oct_notify_decide(e->author_id == m->user_id || oca_model_is_workspace_sender(m, e->author_id),
                             c->muted, oca_model_is_muted_user(m, e->author_id), vip, c->notify_level,
                             men, kw, 0, 0, 0)) {
            c->unread++;
            if (men || kw || vip) c->priority_unread++;   /* the badge's count, not its dot */
        }
        /* Talking mode speaks what arrives from now on (ARCH-111), except
         * one's own messages: you know what you just typed, and hearing it
         * read back -- over the next person's reply, since the queue plays
         * end to end -- is only in the way. A listener too far behind loses
         * the oldest rather than the newest: what is being said now matters
         * more than what was said while the queue was backing up. */
        if (m->listen_channel == e->channel_id && e->author_id != m->user_id &&
            e->msg_kind == OCW_MSG_KIND_MESSAGE) {
            if (m->n_listen_queue == OCA_LISTEN_QUEUE_MAX) {
                memmove(m->listen_queue, m->listen_queue + 1,
                        (OCA_LISTEN_QUEUE_MAX - 1) * sizeof *m->listen_queue);
                m->n_listen_queue--;
                m->listen_skipped++;
            }
            m->listen_queue[m->n_listen_queue++] = e->message_id;
        }
    }
}

const oca_msg *oca_model_last_reactable(const oca_channel *c) {
    if (!c) return NULL;
    for (size_t i = c->n_msgs; i-- > 0;) {
        const oca_msg *msg = &c->msgs[i];
        if (msg->deleted || msg->kind != OCW_MSG_KIND_MESSAGE || !msg->message_id) continue;
        return msg;
    }
    return NULL;
}

size_t oca_model_thread_notify_take(oca_model *m, int quiet, int paused,
                                   oca_thread_notice *out, size_t max) {
    if (!m) return 0;
    size_t kept = 0;
    for (size_t i = 0; i < m->n_notices; i++) {
        oca_thread_notice *n = &m->notices[i];
        const oca_channel *c = NULL;
        for (size_t k = 0; k < m->n_channels; k++)
            if (m->channels[k].channel_id == n->channel_id) { c = &m->channels[k]; break; }
        if (!c) continue;          /* a channel we no longer hold */
        int is_vip = oca_model_is_priority(m, n->author_id);
        /* thread_reply is 1 by construction: the daemon told us this reply is
         * one of ours (ARCH-104), and only such replies are queued. Everything
         * else is ours to supply, and mute, the schedule and the pause still
         * silence it — participation satisfies the mentions LEVEL, it does not
         * step around it. */
        if (!oct_notify_decide(0, c->muted, oca_model_is_muted_user(m, n->author_id), is_vip, c->notify_level,
                              n->mentioned, n->keyword_hit, 1, quiet, paused)) continue;
        if (out && kept < max) out[kept++] = *n;
    }
    m->n_notices = 0;              /* considered once, whatever the verdict */
    return kept;
}

const oca_call_view *oca_model_call(const oca_model *m, uint64_t call_id) {
    for (size_t i = 0; call_id && i < m->n_calls; i++)
        if (m->calls[i].call_id == call_id) return &m->calls[i];
    return NULL;
}

const oca_call_view *oca_model_call_from(const oca_model *m, uint64_t channel_id) {
    for (size_t i = 0; channel_id && i < m->n_calls; i++)
        if (m->calls[i].from_channel == channel_id) return &m->calls[i];
    return NULL;
}

int oca_model_call_invited(const oca_call_view *v, uint64_t user_id) {
    if (!v) return 0;
    for (uint16_t i = 0; i < v->n_invited; i++) if (v->invited[i] == user_id) return 1;
    return 0;
}

size_t oca_model_call_notify_take(oca_model *m, int quiet, int paused,
                                 oca_call_notice *out, size_t max) {
    if (!m) return 0;
    size_t kept = 0;
    for (size_t i = 0; i < m->n_call_notices; i++) {
        oca_call_notice *n = &m->call_notices[i];
        const oca_channel *c = oca_model_channel(m, n->channel_id);
        const oca_call_view *v = oca_model_call(m, n->call_id);
        /* Still standing: not taken, declined or ended since it arrived. */
        if (!v || v->call_id != n->call_id || !oca_model_call_invited(v, m->user_id)) continue;
        int muted = c ? c->muted : 0;
        unsigned level = c ? c->notify_level : OCW_NOTIFY_ALL;
        if (!oct_notify_decide(0, muted, oca_model_is_muted_user(m, n->starter), oca_model_is_priority(m, n->starter),
                              level, 1, 0, 0, quiet, paused)) continue;
        if (out && kept < max) out[kept++] = *n;
    }
    m->n_call_notices = 0;
    return kept;
}

/* CALL_STATE (REQ-303): upsert the call's entry, or drop it when the call is
 * over. An invitation this user did not hold before is queued for the toast
 * pass, under the conversation it was started from (whose mute and level
 * apply), if any. */
/* A call this user has been in: remembered, oldest forgotten first. */
static void call_joined_note(oca_model *m, uint64_t call_id) {
    for (size_t i = 0; i < m->n_call_joined; i++) if (m->call_joined[i] == call_id) return;
    if (m->n_call_joined == OCA_MAX_CALLS_LISTED) {
        memmove(m->call_joined, m->call_joined + 1, (OCA_MAX_CALLS_LISTED - 1) * sizeof m->call_joined[0]);
        m->n_call_joined--;
    }
    m->call_joined[m->n_call_joined++] = call_id;
}

static int call_was_joined(const oca_model *m, uint64_t call_id) {
    for (size_t i = 0; i < m->n_call_joined; i++) if (m->call_joined[i] == call_id) return 1;
    return 0;
}

/* A missed call not yet seen: counted once, the newest kept. */
static void call_missed_note(oca_model *m, uint64_t call_id) {
    for (size_t i = 0; i < m->n_call_missed; i++) if (m->call_missed[i] == call_id) return;
    if (m->n_call_missed == OCA_MAX_CALLS_LISTED) {
        memmove(m->call_missed, m->call_missed + 1, (OCA_MAX_CALLS_LISTED - 1) * sizeof m->call_missed[0]);
        m->n_call_missed--;
    }
    m->call_missed[m->n_call_missed++] = call_id;
}

void oca_model_calls_seen(oca_model *m, uint64_t seen_ms) {
    if (!m) return;
    m->n_call_missed = 0;
    if (seen_ms > m->call_missed_seen_ms) m->call_missed_seen_ms = seen_ms;
}

static void call_state_fold(oca_model *m, const oca_call_view *v) {
    size_t i = 0;
    while (i < m->n_calls && m->calls[i].call_id != v->call_id) i++;
    int had_invite = i < m->n_calls && oca_model_call_invited(&m->calls[i], m->user_id);
    for (uint16_t k = 0; k < v->n_parts; k++) if (v->parts[k] == m->user_id) call_joined_note(m, v->call_id);
    if (v->ended) {
        /* Still asked when it ended -- a decline takes you off the list -- and
         * never in it: missed. */
        if (had_invite && !call_was_joined(m, v->call_id) && v->started_at > m->call_missed_seen_ms)
            call_missed_note(m, v->call_id);
        if (i < m->n_calls) m->calls[i] = m->calls[--m->n_calls];
        return;
    }
    if (i == m->n_calls) {
        if (m->n_calls == OCA_MAX_CALLS_LISTED) return;
        m->n_calls++;
    }
    m->calls[i] = *v;
    if (!had_invite && oca_model_call_invited(v, m->user_id)) {
        if (m->n_call_notices == OCA_MAX_CALL_NOTICES) {
            memmove(m->call_notices, m->call_notices + 1,
                    (OCA_MAX_CALL_NOTICES - 1) * sizeof *m->call_notices);
            m->n_call_notices--;
        }
        oca_call_notice *n = &m->call_notices[m->n_call_notices++];
        n->channel_id = v->from_channel;
        n->call_id = v->call_id;
        n->starter = v->starter;
    }
}

uint8_t oca_model_presence_of(const oca_model *m, uint64_t user_id) {
    /* Disconnected, every presence is what it was when the line dropped -- stale,
     * and yours is simply untrue: nobody can reach you. So nobody reads as
     * present until the connection is back and says so again. */
    if (!m->authed) return OCW_PRESENCE_OFFLINE;
    for (size_t i = 0; i < m->n_presence; i++)
        if (m->presence[i].user_id == user_id) return m->presence[i].status;
    return OCW_PRESENCE_OFFLINE;
}

static void set_status(oca_model *m, const char *s) {
    snprintf(m->status, sizeof m->status, "%s", s ? s : "");
}

uint64_t oca_model_reminder(const oca_model *m, uint64_t message_id) {
    if (!m || !message_id) return 0;
    for (size_t ci = 0; ci < m->n_channels; ci++)
        for (size_t i = 0; i < m->channels[ci].n_msgs; i++)
            if (m->channels[ci].msgs[i].message_id == message_id)
                return m->channels[ci].msgs[i].saved ? m->channels[ci].msgs[i].remind_at : 0;
    for (size_t i = 0; i < m->n_thread_msgs; i++)
        if (m->thread_msgs[i].message_id == message_id)
            return m->thread_msgs[i].saved ? m->thread_msgs[i].remind_at : 0;
    for (size_t i = 0; i < m->n_saved; i++)
        if (m->saved[i].message_id == message_id) return m->saved[i].remind_at;
    return 0;
}

int oca_snippet_offer(const char *text, size_t len) {
    if (!text || len == 0 || len > OCW_SNIPPET_MAX_SIZE) return 0;
    if (len > OCW_SNIPPET_PASTE_BYTES) return 1;
    size_t lines = 1;
    for (size_t i = 0; i < len; i++)
        if (text[i] == '\n' && i + 1 < len && ++lines > OCW_SNIPPET_PASTE_LINES) return 1;
    return 0;
}

/* A page of the call history (CALLS.md §1). The first page (asked from the
 * newest) takes the list's place; one asked from further back goes on the
 * end, a call already held there not twice. */
static void call_history_apply(oca_model *m, const oca_call_history_view *v) {
    int first = !m->call_hist_loaded || (v->count && m->n_call_hist && v->rows[0].started_at >= m->call_hist[0].started_at);
    size_t keep = first ? 0 : m->n_call_hist;
    oca_call_hist_view *g = realloc(m->call_hist, (keep + v->count + 1) * sizeof *g);
    if (!g) return;
    m->call_hist = g;
    m->n_call_hist = keep;
    for (uint16_t i = 0; i < v->count; i++) {
        const oca_call_hist_view *h = &v->rows[i];
        if ((h->flags & OCW_CALL_HIST_MISSED) && h->started_at > m->call_missed_seen_ms) call_missed_note(m, h->call_id);
        if (h->flags & OCW_CALL_HIST_JOINED) call_joined_note(m, h->call_id);
        int dup = 0;
        for (size_t k = 0; k < keep && !dup; k++) dup = g[k].call_id == v->rows[i].call_id;
        if (!dup) g[m->n_call_hist++] = v->rows[i];
    }
    m->call_hist_more = v->more;
    m->call_hist_loaded = 1;
}

/* A call's page. The same call's transcript continued (its lines from where
 * the held ones end) is added to them; anything else takes the page's place. */
static void call_page_apply(oca_model *m, oca_call_page_view *v) {
    oca_call_page_view *h = m->call_page;
    if (h && h->call_id == v->call_id && v->line_from && v->line_from == h->n_lines) {
        /* The held lines first, then these. */
        oca_call_line_view *g = realloc(h->lines, (h->n_lines + v->n_lines + 1) * sizeof *g);
        if (!g) { oca_call_page_view_free(v); return; }
        if (v->n_lines) memcpy(g + h->n_lines, v->lines, v->n_lines * sizeof *g);
        free(v->lines);
        v->lines = g;
        v->n_lines += h->n_lines;
        h->lines = NULL; h->n_lines = 0;
    }
    oca_call_page_view_free(h);
    v->line_from = 0;
    m->call_page = v;
    m->call_page_seq++;
}

/* An admin deleted a call's transcript or one of its recordings: gone from the
 * page held, and from the call's row in the history. */
static void call_deleted_apply(oca_model *m, uint64_t call_id, uint8_t what, uint64_t rec_id) {
    oca_call_page_view *p = m->call_page;
    if (p && p->call_id == call_id) {
        if (what == OCW_CALL_DEL_TRANSCRIPT) {
            for (uint32_t i = 0; i < p->n_lines; i++) free(p->lines[i].text);
            free(p->lines);
            p->lines = NULL; p->n_lines = 0; p->n_lines_total = 0;
            p->has_transcript = 0;
        } else if (what == OCW_CALL_DEL_RECORDING) {
            for (uint16_t i = 0; i < p->n_recordings; i++)
                if (p->recordings[i].id == rec_id) { p->recordings[i] = p->recordings[--p->n_recordings]; break; }
        }
        m->call_page_seq++;
    }
    for (size_t i = 0; i < m->n_call_hist; i++) {
        if (m->call_hist[i].call_id != call_id) continue;
        if (what == OCW_CALL_DEL_TRANSCRIPT) m->call_hist[i].flags &= (uint8_t)~OCW_CALL_HIST_TRANSCRIPT;
        else if (!p || p->call_id != call_id || !p->n_recordings) m->call_hist[i].flags &= (uint8_t)~OCW_CALL_HIST_RECORDING;
    }
}

/* A call's chat, known as one (CALLS.md §1): there to open from the call,
 * in no list. */
static void call_chat_mark(oca_model *m, uint64_t chat, uint64_t call_id) {
    if (!chat || !call_id) return;
    oca_channel *c = channel_ensure(m, chat);
    if (!c) return;
    c->call_id = call_id;
    if (c->kind != OCW_CHANNEL_KIND_DM) c->kind = OCW_CHANNEL_KIND_DM;
}

/* A transcript segment's words, by its id; the oldest dropped when full. */
static void vm_stt_put(oca_model *m, uint32_t seg, const char *text) {
    for (uint8_t i = 0; i < m->n_vm_stt; i++)
        if (m->vm_stt[i].segment_id == seg) { free(m->vm_stt[i].text); m->vm_stt[i].text = strdup(text); return; }
    if (m->n_vm_stt == OCA_VM_SEGMENTS_MAX) {
        free(m->vm_stt[0].text);
        memmove(&m->vm_stt[0], &m->vm_stt[1], (OCA_VM_SEGMENTS_MAX - 1) * sizeof m->vm_stt[0]);
        m->n_vm_stt--;
    }
    m->vm_stt[m->n_vm_stt].segment_id = seg;
    m->vm_stt[m->n_vm_stt].text = strdup(text);
    m->n_vm_stt++;
}

int oca_model_transcript_seg(const oca_model *m, uint32_t segment_id, const char **text) {
    for (uint8_t i = 0; m && i < m->n_vm_stt; i++)
        if (m->vm_stt[i].segment_id == segment_id) { if (text) *text = m->vm_stt[i].text ? m->vm_stt[i].text : ""; return 1; }
    if (text) *text = NULL;
    return 0;
}

void oca_model_transcript_forget(oca_model *m) {
    for (uint8_t i = 0; m && i < m->n_vm_stt; i++) free(m->vm_stt[i].text);
    if (m) m->n_vm_stt = 0;
}

void oca_model_apply(oca_model *m, oca_ev *e) {
    switch (e->type) {
    case OCA_EV_CONNECTED:
        m->connected = true;
        m->retrying = false;
        m->user_id = e->user_id;
        m->last_error[0] = '\0';        /* a live connection clears any prior error */
        m->last_error_kind = OCA_CERR_OTHER; m->last_error_code = 0;
        set_status(m, "connected");
        break;
    case OCA_EV_AUTH_OK:
        m->authed = true;
        m->user_id = e->user_id;
        /* A new session says afresh whether there is anything to show: only an
         * owner's or admin's sign-in is followed by a summary. */
        m->srvalerts_have = 0; m->srvalerts_unacked = m->srvalerts_current = 0; m->n_srvalerts = 0;
        m->srvalerts_seq++;
        m->last_error[0] = '\0';
        m->last_error_kind = OCA_CERR_OTHER; m->last_error_code = 0;
        m->signin_url[0] = '\0';
        m->device_url[0] = m->device_code[0] = m->device_fp[0] = '\0';
        m->signed_out = false;
        /* Self: the server won't tell us. A pause survives a reconnect, and the
         * SNOOZE frame that follows AUTH_OK is what sets it — this only seeds
         * the row. */
        /* Everyone else's presence is what the line said before it dropped:
         * nobody reads as present again until this session says so. */
        m->n_presence = 0;
        presence_set(m, e->user_id, OCW_PRESENCE_ONLINE, m->snooze_until_ms != 0);
        set_status(m, "authenticated");
        /* The net thread asks for this user's drafts on every (re)connect, so
         * bump the sync generation HERE — the reply's terminator then sweeps
         * anything the server did not mention, which is how a draft deleted on
         * another device while we were offline stops being ours. */
        oca_model_drafts_begin(m);
        m->sched_gen++;          /* the same sweep, for what is waiting to send */
        break;
    case OCA_EV_WORKSPACE_INFO:
        m->deployment_mode = e->status;
        m->max_users = e->count;
        m->call_max = e->op;
        m->workspace_mode = e->ws_mode;
        m->max_video_size = e->size;
        snprintf(m->workspace_name, sizeof m->workspace_name, "%s", e->body ? e->body : "");
        snprintf(m->workspace_audience, sizeof m->workspace_audience, "%s", e->ws_audience);
        /* SERVER_BUILD follows on this connection; a daemon too old to send it
         * leaves the field empty rather than showing the last daemon's build. */
        m->server_build[0] = '\0';
        break;
    case OCA_EV_SERVER_BUILD:
        snprintf(m->server_build, sizeof m->server_build, "%s", e->body ? e->body : "");
        break;
    case OCA_EV_SEARCH_CHANNEL_INFO: {
        oca_channel *ch = oca_model_channel(m, e->channel_id);
        if (!ch) break;
        snprintf(ch->sc_query, sizeof ch->sc_query, "%s", e->body ? e->body : "");
        ch->sc_scope = e->op;
        ch->sc_creator = e->user_id;
        ch->kind = OCW_CHANNEL_KIND_SEARCH;
        break;
    }
    case OCA_EV_CHANNEL: {
        oca_channel *c = channel_ensure(m, e->channel_id);
        if (c) {
            c->info_seq++;
            c->joined = e->status;
            c->kind = e->op;                     /* channel vs DM */
            c->is_public = e->is_public;         /* public vs private (REQ-031) */
            /* Out of a private channel or a group message (left, or taken out):
             * it is not this person's to read any more. What was loaded goes, and it leaves
             * the lists, as it is not in the list a sign-in brings; it comes
             * back if they are added again. */
            if ((c->kind == OCW_CHANNEL_KIND || c->kind == OCW_CHANNEL_KIND_DM) && !c->is_public && !c->e2e) {
                if (!c->joined && !c->forgotten) {
                    for (size_t i = 0; i < c->n_msgs; i++) msg_free(&c->msgs[i]);
                    free(c->msgs);
                    c->msgs = NULL;
                    c->n_msgs = c->cap_msgs = 0;
                    c->preview[0] = '\0';
                    c->unread = 0;
                    c->forgotten = 1;
                } else if (c->joined) c->forgotten = 0;
            }
            if (e->user_id) c->peer_id = e->user_id;   /* DM peer (CHANNEL_INFO only) */
            else if (e->n_peers) c->peer_id = 0;       /* grown past two: a group has no one peer */
            /* A group DM's participants (REQ-056). Assigned, not merged: the server's
             * set is the truth, and a group can lose a member. */
            c->n_peers = e->n_peers > 9 ? 9 : e->n_peers;
            for (uint16_t k = 0; k < c->n_peers; k++) c->peers[k] = e->peers[k];
            if (e->server_time) c->last_message_at = e->server_time;
            /* A visit only moves forward: one made here since the list was sent
             * (the conversation opened at sign-in) is kept, or the channel on
             * screen could be offered for tidying as unvisited. */
            if (e->visit_known) {
                if (e->last_visit > c->last_visit) c->last_visit = e->last_visit;
                c->may_leave = e->may_leave;
                m->visits_known = 1;
            }
            if (e->count) {
                c->srv_unread = e->count;
                /* Before any backfill the server's count is all we know, so let
                 * it seed the badge; live BROADCASTs take over from there. */
                if (c->unread == 0) c->unread = (int)e->count;
            }
            if (e->body) { free(c->name); c->name = e->body; e->body = NULL; }
            /* Topic and archived ride on the same frame (ARCH-93): a rename, a
             * topic change and an archive all arrive as CHANNEL_INFO, so this
             * one arm keeps the sidebar and the header honest for all three. */
            c->archived = e->archived;
            if (e->e2e) c->e2e = 1;
            c->call_policy = e->ch_call_policy;
            c->hidden_tabs = e->ch_hidden_tabs;
            if (e->ch_members_known) c->member_count = e->ch_members;
            if (e->created_at) c->created_at = e->created_at;
            if (e->preview) {
                preview_set(m, c->preview, sizeof c->preview, e->preview);
                c->preview_author = e->preview_author;
                c->preview_action = e->action;   /* REQ-058 */
            }
            free(c->topic);
            c->topic = (e->topic && e->topic[0]) ? strdup(e->topic) : NULL;
            c->post_policy = e->ch_post_policy;
            if (e->ch_closed != 2) c->closed = e->ch_closed;   /* CHANNEL_LIST says; CHANNEL_INFO does not */
            if (e->ch_managers_known) {
                c->creator_id = e->ch_creator;
                c->n_managers = 0;
                for (size_t k = 0; k < e->n_ids && k < OCW_MAX_CHANNEL_MANAGERS; k++)
                    c->managers[c->n_managers++] = e->ids[k];
                c->managers_known = 1;
            }
        }
        break;
    }
    case OCA_EV_MESSAGE_VERSIONS:
        oca_versions_free(m->versions);
        m->versions = e->versions;
        e->versions = NULL;
        m->versions_seq++;
        break;
    case OCA_EV_REMINDERS:
        free(m->reminders);
        m->reminders = e->rems;
        m->n_reminders = e->n_rems;
        e->rems = NULL;
        m->reminders_seq++;
        break;
    case OCA_EV_DELETED_FILES:
        free(m->dfiles);
        m->dfiles = e->dfiles;
        m->n_dfiles = e->n_dfiles;
        e->dfiles = NULL;
        m->dfiles_seq++;
        break;
    case OCA_EV_LINKIFIERS:
        lks_free(m);
        for (uint16_t i = 0; i < e->n_lks && i < OCW_MAX_LINKIFIERS; i++) {
            m->lks[i] = e->lks[i];
            m->lk_compiled[i].re = oct_re_compile(e->lks[i].pattern, NULL, 0);   /* NULL: kept, never applied */
            snprintf(m->lk_compiled[i].tmpl, sizeof m->lk_compiled[i].tmpl, "%s", e->lks[i].address);
            m->n_lks++;
        }
        m->lks_seq++;
        oca_model_use_linkifiers(m);
        break;
    case OCA_EV_CHANNEL_DESCRIPTION: {
        /* Both the answer to a fetch and the announcement of a change arrive as
         * this one frame, so one arm serves the About on open and live. */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (c) {
            free(c->description);
            c->description = (e->body && e->body[0]) ? e->body : NULL;
            if (c->description) e->body = NULL;     /* taken */
            c->description_known = 1;
        }
        break;
    }
    case OCA_EV_MESSAGE:
        message_arrived(m, e, &e->body, e->parent_id, 0);
        break;
    case OCA_EV_CAPABILITIES:
        snprintf(m->capabilities, sizeof m->capabilities, "%s", e->body ? e->body : "");
        break;
    case OCA_EV_WORKSPACE_SETTINGS:
        free(m->ws_settings);
        m->ws_settings = e->body;      /* taken: replaced whole, as the daemon sent it */
        e->body = NULL;
        break;
    case OCA_EV_TTS_BEGIN:
        /* Replaces what we knew: the daemon says this again on every reconnect,
         * and it may have been rebuilt without read-aloud in between. */
        m->n_voices = 0;
        snprintf(m->tts_model_version, sizeof m->tts_model_version, "%s", e->body ? e->body : "");
        snprintf(m->tts_preview, sizeof m->tts_preview, "%s", e->topic ? e->topic : "");
        break;
    case OCA_EV_TTS_VOICE:
        if (m->n_voices < OCA_VOICE_MAX) {
            oca_voice *v = &m->voices[m->n_voices++];
            snprintf(v->id, sizeof v->id, "%s", e->body ? e->body : "");
            snprintf(v->label, sizeof v->label, "%s", e->topic ? e->topic : "");
            snprintf(v->lang, sizeof v->lang, "%s", e->preview ? e->preview : "");
        }
        break;
    case OCA_EV_VOICE_PREVIEW:
        free(m->preview_ready);
        m->preview_ready = (uint8_t *)e->body;      /* taken from the event */
        m->preview_ready_len = e->count;
        e->body = NULL;
        break;
    case OCA_EV_LISTEN_AUDIO:
        if (m->listen_channel && e->message_id == m->listen_fetching) {
            free(m->listen_ready);
            m->listen_ready = (uint8_t *)e->body;
            m->listen_ready_len = e->count;
            m->listen_ready_id = e->message_id;
            e->body = NULL;                       /* the model owns the bytes now */
            m->listen_fetching = 0;
        }
        break;
    case OCA_EV_STT_INFO:
        snprintf(m->stt_model_version, sizeof m->stt_model_version, "%s", e->body ? e->body : "");
        snprintf(m->stt_lang, sizeof m->stt_lang, "%s", e->topic ? e->topic : "");
        m->stt_max_ms = e->count;
        break;
    case OCA_EV_STT_TEXT:
        m->stt_answered++;
        /* A video message's transcript: each segment's words kept by its id
         * until the recording is posted (VIDEO-MESSAGES.md §10b). */
        if (e->op == OCW_STT_MODE_TRANSCRIPT) {
            vm_stt_put(m, e->count, e->body ? e->body : "");
            break;
        }
        /* Free talk's words are already a message, arriving as a BROADCAST like
         * any other; only push to talk's are the composer's to take. */
        if (e->op == OCW_STT_MODE_PTT && e->body && e->body[0]) {
            if (m->n_stt_words == OCA_STT_WORDS_MAX) {      /* nobody is taking them: drop the oldest */
                free(m->stt_words[0].text);
                memmove(&m->stt_words[0], &m->stt_words[1], (OCA_STT_WORDS_MAX - 1) * sizeof m->stt_words[0]);
                m->n_stt_words--;
            }
            m->stt_words[m->n_stt_words].text = e->body;
            m->stt_words[m->n_stt_words].channel_id = e->channel_id;
            m->stt_words[m->n_stt_words].thread_root = e->parent_id;
            m->n_stt_words++;
            e->body = NULL;                               /* the model owns it now */
        }
        break;
    case OCA_EV_KEYRING_REFUSED:
        m->keyring_refused_seq++;
        break;
    case OCA_EV_STT_ERROR:
        m->stt_answered++;
        if (e->op == OCW_STT_MODE_TRANSCRIPT) { vm_stt_put(m, e->count, ""); break; }   /* answered, with nothing */
        /* A call's transcript says nothing to the composer: its own view does. */
        if (e->op == OCW_STT_MODE_CALL) break;
        m->stt_error_code = (uint16_t)e->size;
        m->stt_error_seq++;
        break;
    case OCA_EV_LISTEN_SKIP:
        if (e->message_id == m->listen_fetching) {
            m->listen_fetching = 0;
            m->listen_skipped++;
        }
        break;
    case OCA_EV_PRESENCE:
        presence_set(m, e->user_id, e->status, e->op);
        break;
    case OCA_EV_SCHEDULE:
        m->dnd_mode        = OCW_DND_MODE(e->sched_mode);
        m->dnd_default     = (e->sched_mode & OCW_DND_FROM_DEFAULT) != 0;
        m->tz_offset_min   = e->tz_offset_min;
        m->allow_start_min = e->sched_start_min;
        m->allow_end_min   = e->sched_end_min;
        m->n_sched_days    = e->n_sched_days;
        for (uint8_t i = 0; i < e->n_sched_days; i++) m->sched_days[i] = e->sched_days[i];
        break;
    case OCA_EV_ALERT_PREFS:
        m->n_kw_terms = e->n_kw_terms;
        for (uint8_t i = 0; i < e->n_kw_terms; i++)
            snprintf(m->kw_terms[i], sizeof m->kw_terms[i], "%s", e->kw_terms[i]);
        m->n_pri_people = e->n_pri_people;
        for (uint8_t i = 0; i < e->n_pri_people; i++) m->pri_people[i] = e->pri_people[i];
        break;
    case OCA_EV_MUTED_USERS: {
        /* The whole list, as the daemon holds it. Live counting uses it from
         * now on; the counts already standing are the daemon's to redo, which
         * oca_client_set_user_mute asks for with the channel list. */
        size_t n = e->n_ids < OCW_MAX_MUTED_USERS ? e->n_ids : OCW_MAX_MUTED_USERS;
        for (size_t i = 0; i < n; i++) m->muted_users[i] = e->ids[i];
        m->n_muted_users = (uint16_t)n;
        m->muted_seq++;
        break;
    }
    case OCA_EV_SEARCH_EXCLUDED: {
        size_t n = e->n_ids < OCW_MAX_SEARCH_EXCLUDED ? e->n_ids : OCW_MAX_SEARCH_EXCLUDED;
        for (size_t i = 0; i < n; i++) m->search_excluded[i] = e->ids[i];
        m->n_search_excluded = (uint16_t)n;
        break;
    }
    case OCA_EV_INVITEE_JOINED:
        m->invitee_joined_user = e->user_id;
        m->invitee_joined_seq++;
        break;
    case OCA_EV_SIDEBAR_SUGGESTIONS:
        if (e->suggest) m->suggest = *e->suggest;
        m->suggest_known = 1;
        break;
    case OCA_EV_FILE_ACCESS:
        m->file_access_id = e->message_id;
        m->file_access_channel = e->channel_id;
        m->file_access_kind = e->op;
        snprintf(m->file_access_name, sizeof m->file_access_name, "%s", e->body ? e->body : "");
        m->file_access_members = e->fa_members;
        break;
    case OCA_EV_FILE_FOLDERS: {
        uint16_t n = e->n_folders < OCW_MAX_FOLDER_ROWS ? e->n_folders : (uint16_t)OCW_MAX_FOLDER_ROWS;
        free(m->starred);
        m->starred = e->starred; m->n_starred = e->starred ? e->n_starred : 0;
        e->starred = NULL;
        for (uint16_t i = 0; i < n && e->folders; i++) m->file_folders[i] = e->folders[i];
        m->n_file_folders = e->folders ? n : 0;
        m->folders_seq++;
        break;
    }
    case OCA_EV_BLOCKS: {
        size_t n = e->n_ids < OCW_MAX_BLOCKS ? e->n_ids : OCW_MAX_BLOCKS;
        for (size_t i = 0; i < n; i++) m->blocks[i] = e->ids[i];
        m->n_blocks = (uint16_t)n;
        m->dm_privacy = e->status == OCW_DM_PRIVACY_NOBODY ? OCW_DM_PRIVACY_NOBODY : OCW_DM_PRIVACY_ANYONE;
        m->blocks_seq++;
        break;
    }
    case OCA_EV_BLOCK_LIST: {
        size_t n = e->n_ids / 3;
        if (n > OCW_BLOCK_LIST_MAX) n = OCW_BLOCK_LIST_MAX;
        for (size_t i = 0; i < n; i++)
            m->block_list[i] = (ocw_block_entry){ e->ids[3 * i], e->ids[3 * i + 1], e->ids[3 * i + 2] };
        m->n_block_list = (uint16_t)n;
        m->block_list_have = 1;
        break;
    }
    case OCA_EV_READ_RECEIPTS:
        m->share_receipts = e->status ? 1 : 0;
        break;
    case OCA_EV_SNOOZE:
        /* MY pause (REQ-278). The end instant is self-only, so this is the one
         * place a time appears at all; everybody else's is just a flag. */
        m->snooze_until_ms = e->server_time;
        presence_set(m, m->user_id, oca_model_presence_of(m, m->user_id),
                     e->server_time != 0);
        break;
    case OCA_EV_TYPING:
        typing_touch(m, e->channel_id, e->user_id, e->parent_id);
        break;
    case OCA_EV_CHAN_MEMBER: {
        /* Only for the roster currently being loaded — a late frame from a
         * previous channel must not land in this one's list. */
        if (m->chanmem_channel != e->channel_id) break;
        /* Someone already listed is updated, not listed again: two requests for
         * the same roster in flight (opening it, then a refresh) both clear the
         * list before either answer comes, and then both answers arrive. */
        oca_chan_member *had = NULL;
        for (size_t i = 0; i < m->n_chanmem && !had; i++)
            if (m->chanmem[i].user_id == e->user_id) had = &m->chanmem[i];
        if (had) {
            had->role      = e->status;
            had->joined_at = e->server_time;
            break;
        }
        if (m->n_chanmem == m->cap_chanmem) {
            size_t nc = m->cap_chanmem ? m->cap_chanmem * 2 : 16;
            oca_chan_member *g = realloc(m->chanmem, nc * sizeof *g);
            if (!g) break;
            m->chanmem = g; m->cap_chanmem = nc;
        }
        oca_chan_member *cm = &m->chanmem[m->n_chanmem++];
        cm->user_id   = e->user_id;
        cm->role      = e->status;
        cm->joined_at = e->server_time;
        break;
    }
    case OCA_EV_CHAN_MEMBERS_END:
        if (m->chanmem_channel == e->channel_id) m->chanmem_loading = 0;
        break;
    case OCA_EV_FILE: {
        if (files_route(m, e->channel_id, 0) == 1) {   /* search's */
            if (!m->sfiles_loading) break;
            if (m->n_sfiles == m->cap_sfiles) {
                size_t nc = m->cap_sfiles ? m->cap_sfiles * 2 : 32;
                oca_file_view *g = realloc(m->sfiles, nc * sizeof *g);
                if (!g) break;
                m->sfiles = g; m->cap_sfiles = nc;
            }
            oca_file_view *f = &m->sfiles[m->n_sfiles++];
            memset(f, 0, sizeof *f);
            f->id = e->attach_id; f->channel_id = e->channel_id; f->message_id = e->message_id;
            f->uploader_id = e->author_id; f->size = e->size; f->created_at = e->server_time;
            f->reclaimed = e->reclaimed; f->media_kind = e->media_kind; f->duration_ms = e->duration_ms;
            snprintf(f->filename, sizeof f->filename, "%s", e->body ? e->body : "");
            snprintf(f->mime, sizeof f->mime, "%s", e->mime);
            break;
        }
        /* Matched on "a list is in flight", not on the channel: in the
         * workspace-wide view (channel 0) each entry names its OWN channel, so
         * comparing against the requested one would drop every row. The
         * terminator clears `loading`, which is what fences a late frame from a
         * previous request. */
        if (!m->filelist_open || !m->filelist_loading) break;
        if (m->n_files == m->cap_files) {
            size_t nc = m->cap_files ? m->cap_files * 2 : 32;
            oca_file_view *g = realloc(m->files, nc * sizeof *g);
            if (!g) break;
            m->files = g; m->cap_files = nc;
        }
        oca_file_view *f = &m->files[m->n_files++];
        f->id          = e->attach_id;
        f->channel_id  = e->channel_id;      /* the file's own channel */
        f->message_id  = e->message_id;
        f->uploader_id = e->author_id;
        f->size        = e->size;
        f->created_at  = e->server_time;
        f->reclaimed   = e->reclaimed;
        f->media_kind  = e->media_kind;
        f->duration_ms = e->duration_ms;
        snprintf(f->filename, sizeof f->filename, "%s", e->body ? e->body : "");
        snprintf(f->mime, sizeof f->mime, "%s", e->mime);
        break;
    }
    case OCA_EV_FILES_END:
        if (files_route(m, e->channel_id, 1) == 1) {
            m->sfiles_loading = 0;
            m->sfiles_more = (uint8_t)(e->status ? 1 : 0);
            break;
        }
        if (m->filelist_open && m->filelist_channel == e->channel_id) {
            m->filelist_loading = 0;
            m->files_more = (uint8_t)(e->status ? 1 : 0);
        }
        break;
    case OCA_EV_SAVED_MSG: {
        if (!m->saved_open || !m->saved_loading) break;
        if (m->n_saved == m->cap_saved) {
            size_t nc = m->cap_saved ? m->cap_saved * 2 : 16;
            oca_saved_view *g = realloc(m->saved, nc * sizeof *g);
            if (!g) break;
            m->saved = g; m->cap_saved = nc;
        }
        oca_saved_view *sv = &m->saved[m->n_saved++];
        sv->message_id = e->message_id; sv->channel_id = e->channel_id;
        sv->author_id  = e->author_id;  sv->server_time = e->server_time;
        sv->saved_at   = e->pinned_at;
        sv->remind_at  = e->remind_at;   /* REQ-283 */
        sv->done_at    = e->done_at;     /* REQ-231 */
        sv->body = e->body ? strdup(e->body) : NULL;
        sv->action = e->action;   /* REQ-058 */
        snprintf(sv->attach_name, sizeof sv->attach_name, "%s", e->author_name);
        break;
    }
    case OCA_EV_SAVED_END:
        if (m->saved_open) m->saved_loading = 0;
        break;
    case OCA_EV_SESSION_ROW: {
        if (!m->sessions_open) break;
        if (m->n_sessions == m->cap_sessions) {
            size_t nc = m->cap_sessions ? m->cap_sessions * 2 : 8;
            oca_session_row *g = realloc(m->sessions, nc * sizeof *g);
            if (!g) break;
            m->sessions = g; m->cap_sessions = nc;
        }
        oca_session_row *sr = &m->sessions[m->n_sessions++];
        sr->session_id = e->message_id;
        sr->created_at = e->server_time;
        sr->last_seen  = e->pinned_at;      /* the ev's spare timestamp slot */
        sr->expires_at = e->channel_id;    /* 64-bit slot; see net.c */
        sr->current    = e->op;
        snprintf(sr->device, sizeof sr->device, "%s", e->body ? e->body : "");
        break;
    }
    case OCA_EV_SESSIONS_END:
        if (m->sessions_open) m->sessions_loading = 0;
        break;
    case OCA_EV_FILE_CHANNELS_BEGIN:
        m->n_fchans = 0;
        break;
    case OCA_EV_FILE_CHANNEL: {
        if (m->n_fchans == m->cap_fchans) {
            size_t nc = m->cap_fchans ? m->cap_fchans * 2 : 16;
            oca_chan_count *g = realloc(m->fchans, nc * sizeof *g);
            if (!g) break;
            m->fchans = g; m->cap_fchans = nc;
        }
        m->fchans[m->n_fchans].channel_id = e->channel_id;
        m->fchans[m->n_fchans].count      = (uint32_t)e->count;
        m->n_fchans++;
        break;
    }
    case OCA_EV_PROFILE_INFO: {
        /* Unpack the \x1f-separated fields packed in net.c — kept beside the struct
         * being filled, so the two halves are read together. */
        oca_member *mem = NULL;
        for (size_t i = 0; i < m->n_users; i++)
            if (m->users[i].user_id == e->user_id) { mem = &m->users[i]; break; }
        if (!mem) break;                 /* not in the roster: nothing to attach to */
        const char *f[10] = { "", "", "", "", "", "", "", "", "", "" };
        char buf[920];
        snprintf(buf, sizeof buf, "%s", e->body ? e->body : "");
        int nf = 0;
        f[nf++] = buf;
        for (char *q = buf; *q && nf < 10; q++)
            if (*q == '\x1f') { *q = '\0'; f[nf++] = q + 1; }
        /* Each field is a bounded copy out of the 768-byte split buffer above,
         * so the precision states the destination's own bound rather than
         * leaving a compiler to work out that a pointer into `buf` could carry
         * 767 bytes into a 64-byte field. It is the same fact snprintf already
         * enforces, said where a reader and a compiler can both see it -- and
         * which of the two notices depends on the compiler's version, which is
         * not a thing worth having an opinion vary on. */
#define FOLD_FIELD(dst, src) \
        snprintf((dst), sizeof (dst), "%.*s", (int)(sizeof (dst) - 1), (src))
        if (f[0][0]) FOLD_FIELD(mem->name, f[0]);
        FOLD_FIELD(mem->status_emoji, f[1]);
        FOLD_FIELD(mem->status_text,  f[2]);
        FOLD_FIELD(mem->title,        f[3]);
        FOLD_FIELD(mem->timezone,     f[4]);
        FOLD_FIELD(mem->full_name,    f[5]);
        FOLD_FIELD(mem->pronouns,     f[6]);
        FOLD_FIELD(mem->phone,        f[7]);
        FOLD_FIELD(mem->voice_id,     f[8]);
        FOLD_FIELD(mem->pronunciation, f[9]);
#undef FOLD_FIELD
        mem->status_expires = e->server_time;
        mem->avatar_id      = e->message_id;
        mem->ooo_start      = e->ooo_start;
        mem->ooo_end        = e->ooo_end;
        snprintf(mem->ooo_message, sizeof mem->ooo_message, "%s", e->ooo_message);
        if (e->op) mem->role = e->op;
        user_relabel(mem);
        /* Their values for the workspace's fields: the frame carries all of
         * them, so theirs are replaced whole. */
        {
            size_t keep = 0;
            for (size_t i = 0; i < m->n_pfvals; i++)
                if (m->pfvals[i].user_id != e->user_id) m->pfvals[keep++] = m->pfvals[i];
            m->n_pfvals = keep;
            for (uint8_t i = 0; i < e->n_pfs; i++) {
                if (m->n_pfvals == m->cap_pfvals) {
                    size_t nc = m->cap_pfvals ? m->cap_pfvals * 2 : 32;
                    oca_pfvalue *g = realloc(m->pfvals, nc * sizeof *g);
                    if (!g) break;
                    m->pfvals = g; m->cap_pfvals = nc;
                }
                oca_pfvalue *v = &m->pfvals[m->n_pfvals++];
                v->user_id = e->user_id;
                v->field_id = e->pfs[i].id;
                snprintf(v->value, sizeof v->value, "%s", e->pfs[i].text);
            }
        }
        if (e->user_id == m->user_id) m->self_profile_seq++;
        break;
    }
    case OCA_EV_PROFILE_FIELDS: {
        m->n_pfields = 0;
        for (uint8_t i = 0; i < e->n_pfs && m->n_pfields < OCW_MAX_PROFILE_FIELDS; i++) {
            oca_pfield *f = &m->pfields[m->n_pfields++];
            f->id = e->pfs[i].id;
            f->kind = e->pfs[i].kind;
            f->position = e->pfs[i].position;
            snprintf(f->label, sizeof f->label, "%.*s", (int)OCW_PROFILE_FIELD_LABEL_MAX, e->pfs[i].text);
            snprintf(f->section, sizeof f->section, "%s", e->pfs[i].section);
        }
        /* A value for a field that is gone goes with it. */
        size_t keep = 0;
        for (size_t i = 0; i < m->n_pfvals; i++) {
            int known = 0;
            for (uint8_t k = 0; k < m->n_pfields; k++) if (m->pfields[k].id == m->pfvals[i].field_id) known = 1;
            if (known) m->pfvals[keep++] = m->pfvals[i];
        }
        m->n_pfvals = keep;
        m->pfields_seq++;
        break;
    }
    case OCA_EV_INVITE_ROW: {
        if (!m->invites_open) break;
        if (m->n_invites == m->cap_invites) {
            size_t nc = m->cap_invites ? m->cap_invites * 2 : 16;
            oca_invite_row *g = realloc(m->invites, nc * sizeof *g);
            if (!g) break;
            m->invites = g; m->cap_invites = nc;
        }
        oca_invite_row *iv = &m->invites[m->n_invites++];
        iv->invite_id  = e->message_id;
        iv->role       = e->op;
        iv->expires_at = e->server_time;
        iv->created_by = e->user_id;
        iv->uses       = e->uses;
        iv->used       = e->used;
        break;
    }
    case OCA_EV_INVITE_END:
        if (m->invites_open) m->invites_loading = 0;
        break;
    case OCA_EV_INVITE_REVOKED:
        /* Drop the row locally so the list does not need a second round trip. */
        for (size_t i = 0; i < m->n_invites; i++)
            if (m->invites[i].invite_id == e->message_id) {
                memmove(&m->invites[i], &m->invites[i + 1],
                        (m->n_invites - i - 1) * sizeof *m->invites);
                m->n_invites--;
                break;
            }
        break;
    case OCA_EV_FOUND_AT_TIME:
        /* Where a jump to a date lands: the frontend opens it as a permalink. */
        m->found_channel = e->channel_id; m->found_parent = e->parent_id;
        m->found_mid = e->message_id; m->found_time = e->server_time;
        m->found_exact = e->op;
        m->found_seq++;
        break;
    case OCA_EV_COLLAPSED:
        /* Mine on every device: the message itself, wherever it is held. */
        for (size_t ci = 0; ci < m->n_channels; ci++) {
            oca_channel *c = &m->channels[ci];
            for (size_t i = 0; i < c->n_msgs; i++)
                if (c->msgs[i].message_id == e->message_id) { c->msgs[i].collapsed = e->op ? 1 : 0; break; }
        }
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == e->message_id) { m->thread_msgs[i].collapsed = e->op ? 1 : 0; break; }
        break;
    case OCA_EV_SAVED_UPDATED:
        /* Mark the message itself, in every list that can hold it, so the
         * transcript can show a bookmark without the Later view ever being
         * opened. Both lists for the reason msg_set_saved states. */
        for (size_t ci = 0; ci < m->n_channels; ci++) {
            oca_channel *c = &m->channels[ci];
            for (size_t i = 0; i < c->n_msgs; i++)
                if (c->msgs[i].message_id == e->message_id) { msg_set_saved(&c->msgs[i], e); break; }
        }
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == e->message_id) {
                msg_set_saved(&m->thread_msgs[i], e);
                break;
            }
        /* Drop it from an open list on unsave, so the view cannot show a row
         * the server no longer has. */
        if (m->saved_open && e->op == 0)
            for (size_t i = 0; i < m->n_saved; i++)
                if (m->saved[i].message_id == e->message_id) {
                    free(m->saved[i].body);
                    memmove(&m->saved[i], &m->saved[i + 1],
                            (m->n_saved - i - 1) * sizeof *m->saved);
                    m->n_saved--;
                    break;
                }
        /* A reminder set, changed or cleared (REQ-283), or the item checked off
         * or back (REQ-231), on any device. */
        if (e->op != 0)
            for (size_t i = 0; i < m->n_saved; i++)
                if (m->saved[i].message_id == e->message_id) {
                    m->saved[i].remind_at = e->remind_at;
                    m->saved[i].done_at = e->done_at;
                    break;
                }
        break;
    case OCA_EV_TODO_ITEM: {
        /* One of my to-dos, listed or changed on any device: replaced, added, or gone. */
        size_t at = m->n_tasks;
        for (size_t i = 0; i < m->n_tasks; i++) if (m->tasks[i].id == e->message_id) { at = i; break; }
        if (e->op) {
            if (at < m->n_tasks) { memmove(&m->tasks[at], &m->tasks[at + 1], (m->n_tasks - at - 1) * sizeof *m->tasks); m->n_tasks--; }
            break;
        }
        if (at == m->n_tasks) {
            if (m->n_tasks == m->cap_tasks) {
                size_t nc = m->cap_tasks ? m->cap_tasks * 2 : 16;
                oca_task_view *g = realloc(m->tasks, nc * sizeof *g);
                if (!g) break;
                m->tasks = g; m->cap_tasks = nc;
            }
            m->n_tasks++;
        }
        oca_task_view *t = &m->tasks[at];
        t->id = e->message_id; t->due_at = e->due_at; t->remind_at = e->remind_at;
        t->done_at = e->done_at; t->created_at = e->server_time;
        snprintf(t->text, sizeof t->text, "%s", e->body ? e->body : "");
        break;
    }
    case OCA_EV_ACTIVITY: {
        /* A reminder that comes due while connected arrives as one entry, not
         * as part of a list: the frontend is told, once (REQ-283). */
        if (e->status == OCW_ACT_REMINDER && !(m->activity_open && m->activity_loading)) {
            m->reminder_mid = e->message_id;
            m->reminder_channel = e->channel_id;
            m->reminder_todo = 0;
            m->reminder_seq++;
            break;
        }
        if (e->status == OCW_ACT_TODO && !(m->activity_open && m->activity_loading)) {
            m->reminder_mid = m->reminder_channel = 0;      /* a to-do's: its id and text */
            m->reminder_todo = e->message_id;
            snprintf(m->reminder_todo_text, sizeof m->reminder_todo_text, "%s", e->body ? e->body : "");
            m->reminder_seq++;
            break;
        }
        if (!m->activity_open || !m->activity_loading || m->activity_pending > 1) break;   /* a superseded answer's */
        if (m->n_activity == m->cap_activity) {
            size_t nc = m->cap_activity ? m->cap_activity * 2 : 32;
            oca_activity_view *g = realloc(m->activity, nc * sizeof *g);
            if (!g) break;
            m->activity = g; m->cap_activity = nc;
        }
        oca_activity_view *av = &m->activity[m->n_activity++];
        av->kind = e->status; av->message_id = e->message_id;
        av->channel_id = e->channel_id; av->actor_id = e->user_id;
        av->at = e->server_time;
        av->text = e->body ? strdup(e->body) : NULL;
        av->action = e->action;   /* REQ-058 */
        break;
    }
    case OCA_EV_ACTIVITY_END:
        if (m->activity_pending) m->activity_pending--;
        if (m->activity_open && !m->activity_pending) { m->activity_loading = 0; m->activity_seen = e->pinned_at; }
        break;
    case OCA_EV_ALT_TEXT:
        for (size_t ci = 0; ci < m->n_channels; ci++)
            for (size_t i = 0; i < m->channels[ci].n_msgs; i++)
                if (m->channels[ci].msgs[i].message_id == e->message_id) msg_set_alt(&m->channels[ci].msgs[i], e);
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == e->message_id) msg_set_alt(&m->thread_msgs[i], e);
        break;
    case OCA_EV_BOOKMARKS: {
        /* The whole list, replacing what was there. */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (!c) break;
        bookmarks_free(c);
        c->bookmarks_known = 1;
        if (!e->n_bms || !e->bms) break;
        c->bookmarks = e->bms;           /* taken from the event */
        c->n_bookmarks = e->n_bms;
        ((oca_ev *)e)->bms = NULL;
        ((oca_ev *)e)->n_bms = 0;
        break;
    }
    case OCA_EV_CHANNEL_FEEDS: {
        /* The whole list, replacing what was there. */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (!c) break;
        feeds_free(c);
        c->feeds_known = 1;
        if (!e->n_feeds || !e->feeds) break;
        c->feeds = e->feeds;             /* taken from the event */
        c->n_feeds = e->n_feeds;
        ((oca_ev *)e)->feeds = NULL;
        ((oca_ev *)e)->n_feeds = 0;
        break;
    }
    case OCA_EV_CONV_CLOSED: {
        oca_channel *cc = oca_model_channel(m, e->channel_id);
        if (cc) cc->closed = e->op ? 1 : 0;
        break;
    }
    case OCA_EV_DMCONV: {
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (!c) break;
        c->dmc_proposer = e->user_id;
        snprintf(c->dmc_name, sizeof c->dmc_name, "%s", (e->user_id && e->body) ? e->body : "");
        c->dmc_n = 0;
        for (size_t k = 0; e->user_id && k < e->n_ids && k < sizeof c->dmc_agreed / sizeof c->dmc_agreed[0]; k++)
            c->dmc_agreed[c->dmc_n++] = e->ids[k];
        break;
    }
    case OCA_EV_MAIL_ADDRESS: {
        struct oca_mail_address *a = e->channel_id ? &m->mail_channel : &m->mail_mine;
        free(a->allow);
        *a = (struct oca_mail_address){ 1, e->mail_sources, e->mail_on, e->mail_policy, e->channel_id, "", e->mail_allow };
        snprintf(a->address, sizeof a->address, "%s", e->body ? e->body : "");
        e->mail_allow = NULL;        /* taken */
        break;
    }
    case OCA_EV_EMAIL_PREFS:
        m->email_known = 1;
        m->email = e->email;
        break;
    case OCA_EV_RECAP:
        m->recap_known = 1;
        m->recap_time = e->recap_time;
        m->recap_days = e->recap_days;
        m->recap_n = 0;
        for (size_t k = 0; k < e->n_ids && m->recap_n < OCW_RECAP_MAX; k++) m->recap_ch[m->recap_n++] = e->ids[k];
        break;
    case OCA_EV_PIN: {
        /* Mark the message in the transcript. Arriving for a message we have not
         * loaded is normal (backfill order, or another client's pin far up the
         * scroll) and is simply dropped — the flag rides along when that message
         * is eventually replayed. */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (c)
            for (size_t i = 0; i < c->n_msgs; i++)
                if (c->msgs[i].message_id == e->message_id) {
                    msg_set_pinned(&c->msgs[i], e);
                    break;
                }
        /* A thread reply is NOT in the channel's message list, so marking only
         * that list left a pinned reply looking unpinned in the thread pane —
         * and its menu still offering "Pin", which made unpinning it from there
         * impossible (a re-pin is a no-op). The same omission, twice. */
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == e->message_id) {
                msg_set_pinned(&m->thread_msgs[i], e);
                break;
            }
        /* Keep an open pins overlay honest: an unpin from anywhere removes the
         * row rather than leaving a stale entry that 404s when clicked. */
        if (m->pinlist_open && m->pinlist_channel == e->channel_id && e->op != 1) {
            for (size_t i = 0; i < m->n_pins; i++) {
                if (m->pins[i].message_id == e->message_id) {
                    free(m->pins[i].body);
                    memmove(&m->pins[i], &m->pins[i + 1],
                            (m->n_pins - i - 1) * sizeof *m->pins);
                    m->n_pins--;
                    break;
                }
            }
        }
        break;
    }
    case OCA_EV_PINNED_MSG: {
        if (!m->pinlist_open || m->pinlist_channel != e->channel_id) break;
        if (m->n_pins == m->cap_pins) {
            size_t nc = m->cap_pins ? m->cap_pins * 2 : 16;
            oca_pinned_row *g = realloc(m->pins, nc * sizeof *g);
            if (!g) break;
            m->pins = g; m->cap_pins = nc;
        }
        oca_pinned_row *pr = &m->pins[m->n_pins++];
        pr->message_id  = e->message_id;
        pr->author_id   = e->author_id;
        pr->server_time = e->server_time;
        pr->pinned_by   = e->user_id;
        pr->pinned_at   = e->pinned_at;
        pr->body        = e->body ? strdup(e->body) : NULL;
        pr->action      = e->action;   /* REQ-058 */
        snprintf(pr->attach_name, sizeof pr->attach_name, "%s", e->author_name);
        break;
    }
    case OCA_EV_SUMMARY: {
        /* Only the answer to the open request: an abandoned or replaced one is
         * dropped, as the daemon still makes it and keeps it for next time. */
        if (!m->summary_open || !m->summary_loading || e->req_id != m->summary_req) break;
        m->summary_loading = 0;
        m->summary_status = e->status;
        if (e->status == OCW_SUM_OK) {
            const char *b = e->body ? e->body : "";
            if (oca_summary_view_parse(b, strlen(b), &m->summary) == 0) {
                m->summary_start = e->span_start;
                m->summary_end = e->span_end;
                break;
            }
            m->summary_status = OCW_SUM_FAILED;
            m->summary_error = strdup("The summary could not be read.");
        } else {
            m->summary_error = strdup(e->body && *e->body ? e->body : "No summary.");
        }
        break;
    }
    case OCA_EV_PDM: {
        oca_pdm_view *v = oca_model_pdm(m, e->channel_id);
        if (!v && e->channel_id && e->pdm_kind != OCA_PDM_EV_ENDED && m->n_pdms < OCA_PDM_VIEW_MAX) {
            v = &m->pdms[m->n_pdms++];
            memset(v, 0, sizeof *v);
            v->id = e->channel_id;
            v->peer = e->user_id;
        }
        m->pdm_seq++;
        if (!v && e->pdm_kind == OCA_PDM_EV_ENDED && !e->channel_id) {
            m->pdm_refused_peer = e->user_id;
            m->pdm_refused_seq++;
        }
        if (!v) break;
        v->state = e->pdm_kind;
        if (e->pdm_kind == OCA_PDM_EV_ENDED) v->reason = e->pdm_reason;
        if (e->pdm_safety[0]) snprintf(v->safety, sizeof v->safety, "%s", e->pdm_safety);
        break;
    }
    case OCA_EV_SUMMARY_READY: {
        /* Told again at every sign-in until seen: kept once. */
        if (oca_model_summary_notice(m, e->summary_id)) break;
        if (m->n_sum_notices == m->cap_sum_notices) {
            size_t nc = m->cap_sum_notices ? m->cap_sum_notices * 2 : 8;
            oca_summary_notice *nv = realloc(m->sum_notices, nc * sizeof *nv);
            if (!nv) break;
            m->sum_notices = nv;
            m->cap_sum_notices = nc;
        }
        oca_summary_notice *n = &m->sum_notices[m->n_sum_notices++];
        memset(n, 0, sizeof *n);
        n->id = e->summary_id;
        n->channel_id = e->channel_id;
        n->start_ms = e->span_start;
        n->end_ms = e->span_end;
        n->made_at_ms = e->made_at;
        n->scope = e->sum_scope;
        n->status = (uint8_t)e->status;
        break;
    }
    case OCA_EV_SUMMARY_QUEUED:
        if (m->summary_open && m->summary_loading && e->req_id == m->summary_req)
            m->summary_position = (int32_t)e->count;
        break;
    case OCA_EV_PINS_END:
        if (m->pinlist_open && m->pinlist_channel == e->channel_id)
            m->pinlist_loading = 0;
        break;
    case OCA_EV_REACTION: {
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (c) {
            for (size_t i = 0; i < c->n_msgs; i++) {
                if (c->msgs[i].message_id == e->message_id) {
                    msg_apply_reaction(&c->msgs[i], e->emoji, e->count, e->op,
                                       e->user_id == m->user_id);
                    break;
                }
            }
        }
        /* The open who-reacted list is a snapshot: a reaction to its message
         * makes it stale, whoever made it. */
        if (m->reactlist_open && e->message_id == m->reactlist_message) {
            m->reactlist_resend = 1;
            m->reactlist_resend_channel = e->channel_id;
        }
        break;
    }
    case OCA_EV_ACTION: {
        /* An action on its own frame (REQ-058): a replay's, or one for a
         * message the net thread was not holding. Applied wherever the message
         * is -- the channel's list and an open thread -- and, when it is the
         * channel's newest, to the preview the sidebar reads. */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        for (size_t i = 0; c && i < c->n_msgs; i++)
            if (c->msgs[i].message_id == e->message_id) {
                oca_msg *msg = &c->msgs[i];
                msg_set_action(msg, e);
                if (i + 1 == c->n_msgs && msg->body && c->preview_author == msg->author_id) {
                    preview_set(m, c->preview, sizeof c->preview,
                                msg->action.present ? msg->body + msg->action.start : msg->body);
                    c->preview_action = msg->action.present;
                }
                break;
            }
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == e->message_id) { msg_set_action(&m->thread_msgs[i], e); break; }
        break;
    }
    case OCA_EV_POLL: {
        /* A poll (REQ-225), wherever its message is: the channel's list and
         * an open thread, as an action is. */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        for (size_t i = 0; c && i < c->n_msgs; i++)
            if (c->msgs[i].message_id == e->message_id) { msg_set_poll(&c->msgs[i], e->poll); break; }
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == e->message_id) { msg_set_poll(&m->thread_msgs[i], e->poll); break; }
        break;
    }
    case OCA_EV_TODO: {
        /* A to-do list, wherever its message is held, as a poll is. */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        for (size_t i = 0; c && i < c->n_msgs; i++)
            if (c->msgs[i].message_id == e->message_id) { msg_set_todo(&c->msgs[i], e); break; }
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == e->message_id) { msg_set_todo(&m->thread_msgs[i], e); break; }
        break;
    }
    case OCA_EV_POLL_VOTERS:
        if (m->voterlist_open && e->message_id == m->voterlist_message) {
            if (m->n_voters == m->cap_voters) {
                size_t cap = m->cap_voters ? m->cap_voters * 2 : 16;
                oca_voter_row *g = realloc(m->voters, cap * sizeof *g);
                if (!g) break;
                m->voters = g; m->cap_voters = cap;
            }
            m->voters[m->n_voters].user_id = e->user_id;
            m->voters[m->n_voters].option = e->poll_option;
            m->n_voters++;
        }
        break;
    case OCA_EV_FORWARD: {
        /* What a forwarded message points at (REQ-057). Replace rather than
         * append: a message forwards exactly one thing, so the replay after a
         * reconnect must overwrite what the live frame already set rather than
         * accumulate a second copy of it. */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (!c) break;
        oca_msg *msg = NULL;
        for (size_t i = 0; i < c->n_msgs; i++)
            if (c->msgs[i].message_id == e->message_id) { msg = &c->msgs[i]; break; }
        if (!msg || msg->deleted) break;
        if (!msg->forward) {
            msg->forward = calloc(1, sizeof *msg->forward);
            if (!msg->forward) break;
        }
        free(msg->forward->excerpt);
        free(msg->forward->attach_name);
        msg->forward->attach_name = strdup(e->src_attach_name);
        msg->forward->src_channel = e->src_channel;
        msg->forward->src_message = e->src_message;
        msg->forward->src_author  = e->author_id;
        msg->forward->n_attach    = e->src_n_attach;
        msg->forward->src_action  = e->action;   /* REQ-058 */
        msg->forward->excerpt     = e->body;   /* steal, like an edit does */
        e->body = NULL;
        break;
    }
    case OCA_EV_UNFURL: {
        /* Upsert by url: a re-fetch (after an edit re-added the address, or a
         * replay after reconnect) replaces rather than duplicates (REQ-222). */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (!c || !e->body || !e->topic) break;
        oca_msg *msg = NULL;
        for (size_t i = 0; i < c->n_msgs; i++)
            if (c->msgs[i].message_id == e->message_id) { msg = &c->msgs[i]; break; }
        if (!msg || msg->deleted) break;
        oca_msg_unfurl *slot = NULL;
        for (uint8_t i = 0; i < msg->n_unfurls; i++)
            if (strcmp(msg->unfurls[i].url, e->body) == 0) { slot = &msg->unfurls[i]; break; }
        if (!slot) {
            if (msg->n_unfurls >= 3) break;   /* the daemon caps at 3 per message */
            if (msg->n_unfurls == msg->cap_unfurls) {
                uint8_t cap = msg->cap_unfurls ? (uint8_t)(msg->cap_unfurls * 2) : 2;
                oca_msg_unfurl *g = realloc(msg->unfurls, cap * sizeof *g);
                if (!g) break;
                msg->unfurls = g;
                msg->cap_unfurls = cap;
            }
            slot = &msg->unfurls[msg->n_unfurls++];
            memset(slot, 0, sizeof *slot);
        }
        free(slot->url); free(slot->title); free(slot->descr);
        slot->url   = e->body;    e->body = NULL;     /* steal, like an edit does */
        slot->title = e->topic;   e->topic = NULL;
        slot->descr = e->preview; e->preview = NULL;
        break;
    }
    case OCA_EV_EDIT: {
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (c) {
            for (size_t i = 0; i < c->n_msgs; i++) {
                if (c->msgs[i].message_id == e->message_id) {
                    /* An edit stores no mentions (PROTOCOL.md §5.5), so the
                     * message keeps its broadcast_stored: whether a broadcast
                     * counts is the new text's against the send's row
                     * (REQ-221), never a guess from the text it replaces. */
                    free(c->msgs[i].body);
                    c->msgs[i].body = e->body;   /* steal the new text */
                    e->body = NULL;
                    c->msgs[i].edited = 1;
                    /* The previews described the OLD body; the daemon dropped
                     * its rows and re-fetches, so the model matches (REQ-222). */
                    msg_clear_unfurls(&c->msgs[i]);
                    /* And the action it may now be, or no longer is (REQ-058). */
                    msg_set_action(&c->msgs[i], e);
                    /* The conversation's newest, by the preview's author: the
                     * preview the sidebar reads takes the new text, by the
                     * rule an action on its own frame uses. An older message's
                     * edit leaves it as it was. */
                    oca_msg *msg = &c->msgs[i];
                    if (i + 1 == c->n_msgs && msg->body && c->preview_author == msg->author_id) {
                        preview_set(m, c->preview, sizeof c->preview,
                                    msg->action.present ? msg->body + msg->action.start : msg->body);
                        c->preview_action = msg->action.present;
                    }
                    break;
                }
            }
        }
        break;
    }
    case OCA_EV_DELETE: {
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (c) {
            for (size_t i = 0; i < c->n_msgs; i++) {
                if (c->msgs[i].message_id == e->message_id) { msg_tombstone(&c->msgs[i]); break; }
            }
        }
        /* A deleted thread reply lives in the open thread, not the channel list
         * — the same omission that hid a pinned reply (the same lesson, twice). */
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == e->message_id) {
                msg_tombstone(&m->thread_msgs[i]);
                break;
            }
        break;
    }
    case OCA_EV_MESSAGE_MOVED: {
        m->moved_mid = e->message_id;
        m->moved_seq++;
        /* Gone from where it was (REQ-053): out of the channel's scroll, or out
         * of the open thread with its root counting one fewer. A thread moved
         * whole takes the open thread's view with it. */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        for (size_t i = 0; c && i < c->n_msgs; i++)
            if (c->msgs[i].message_id == e->message_id) {
                msg_free(&c->msgs[i]);
                memmove(&c->msgs[i], &c->msgs[i + 1], (c->n_msgs - i - 1) * sizeof *c->msgs);
                c->n_msgs--;
                break;
            }
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == e->message_id && m->thread_parent != e->message_id) {
                msg_free(&m->thread_msgs[i]);
                memmove(&m->thread_msgs[i], &m->thread_msgs[i + 1],
                        (m->n_thread_msgs - i - 1) * sizeof *m->thread_msgs);
                m->n_thread_msgs--;
                for (size_t k = 0; c && k < c->n_msgs; k++)
                    if (c->msgs[k].message_id == m->thread_parent) {
                        if (c->msgs[k].reply_count) c->msgs[k].reply_count--;
                        break;
                    }
                break;
            }
        if (m->thread_open && m->thread_parent == e->message_id) m->thread_channel = e->to_channel;
        /* Where it went: read back as any other rows, if this client holds that
         * conversation at all. */
        oca_channel *d = oca_model_channel(m, e->to_channel);
        if (e->parent_id) {
            for (size_t k = 0; d && k < d->n_msgs; k++)
                if (d->msgs[k].message_id == e->parent_id) { d->msgs[k].reply_count++; break; }
            if (m->thread_open && m->thread_parent == e->parent_id) m->moved_fetch_thread = 1;
        } else if (d && d->n_msgs) {
            m->moved_fetch_channel = e->to_channel;
            m->moved_fetch_message = e->message_id;
        }
        break;
    }
    case OCA_EV_RESTORE: {
        /* Back over its tombstone, in both lists it may be in; its files follow
         * as ATTACH events and fold on as for any message. */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        for (size_t i = 0; c && i < c->n_msgs; i++)
            if (c->msgs[i].message_id == e->message_id) {
                msg_untombstone(&c->msgs[i], e->body);
                msg_set_action(&c->msgs[i], e);   /* back with its body (REQ-058) */
                c->msgs[i].broadcast_stored = e->broadcast_stored;   /* REQ-221 */
                break;
            }
        for (size_t i = 0; i < m->n_thread_msgs; i++)
            if (m->thread_msgs[i].message_id == e->message_id) {
                msg_untombstone(&m->thread_msgs[i], e->body);
                msg_set_action(&m->thread_msgs[i], e);
                m->thread_msgs[i].broadcast_stored = e->broadcast_stored;
                break;
            }
        break;
    }
    case OCA_EV_THREAD_REPLY: {
        bump_reply_count(m, e->parent_id, e->count);   /* mark the parent in scroll */
        if (!(m->thread_replay && e->parent_id == m->thread_parent)) {   /* a live reply opens it again */
            oca_channel *rc = oca_model_channel(m, e->channel_id);
            if (rc) rc->closed = 0;
        }
        /* Also posted to the main scroll (REQ-062): a copy of the body for the
         * channel's, taken now, before the open thread takes this one. Live
         * replies only: a thread's replay is history, and the main scroll's own
         * replay brings its copy as a BROADCAST with the thread in `parent_id`. */
        int to_scroll = e->also_channel && !(m->thread_replay && e->parent_id == m->thread_parent);
        char *scroll_body = (to_scroll && e->body) ? strdup(e->body) : NULL;
        int noticed = 0;
        /* Worth interrupting for? Only if the daemon says this thread is one of
         * mine (REQ-061), only if I did not write it, and only if this is news
         * rather than the history I just asked for — a replay's frames are
         * these same frames, and its participation byte is just as true. */
        if (e->participant && e->author_id != m->user_id && !m->thread_replay) {
            notice_push(m, e);
            noticed = 1;
            /* The Threads view's unread is server-supplied and refreshed only by
             * a list (REQ-062), so move it here too: the badge should follow the
             * toast, not wait for the next LIST_THREADS. A muted person's reply
             * is no badge, as the daemon's count leaves it out (REQ-284). */
            if (!oca_model_is_muted_user(m, e->author_id))
                for (size_t i = 0; i < m->n_threads; i++)
                    if (m->threads[i].root_id == e->parent_id) { m->threads[i].unread++; break; }
        }
        if (m->thread_open && e->parent_id == m->thread_parent) {
            size_t before = m->n_thread_msgs;
            thread_append(m, e->message_id, e->author_id, e->server_time, &e->body);
            if (m->n_thread_msgs > before) {
                msg_set_action(&m->thread_msgs[m->n_thread_msgs - 1], e);
                m->thread_msgs[m->n_thread_msgs - 1].broadcast_stored = e->broadcast_stored;   /* REQ-221 */
                m->thread_msgs[m->n_thread_msgs - 1].kind = e->msg_kind;   /* a call's card in a thread (REQ-304) */
                m->thread_msgs[m->n_thread_msgs - 1].call_id = e->call_id;
                snprintf(m->thread_msgs[m->n_thread_msgs - 1].via, sizeof m->thread_msgs[0].via, "%s", e->via);
                snprintf(m->thread_msgs[m->n_thread_msgs - 1].author_name, sizeof m->thread_msgs[0].author_name, "%s", e->author_name);
                snprintf(m->thread_msgs[m->n_thread_msgs - 1].author_icon, sizeof m->thread_msgs[0].author_icon, "%s", e->author_icon);
            }
        }
        if (to_scroll) {
            message_arrived(m, e, &scroll_body, e->parent_id, noticed);
            free(scroll_body);                       /* not taken: a redelivery */
        }
        break;
    }
    case OCA_EV_THREAD_END:
        /* The replay is done; anything arriving from here is live. */
        if (e->parent_id == m->thread_parent) m->thread_replay = 0;
        break;
    case OCA_EV_THREAD_META:
        set_thread_meta(m, e);
        break;
    case OCA_EV_SEARCH_RESULT:
        if (m->search_open) {
            /* message_id 0 is an empty page's end, not a hit. */
            if (e->message_id)
                search_append(m, e->message_id, e->channel_id, e->author_id, e->server_time, e->action, e->rank, &e->body);
            /* The latest page's: only a page's last event carries its
             * truncation, every earlier row 0, so the page's end decides. */
            m->search_truncated = e->status ? 1 : 0;
            m->search_answered = 1;
        }
        break;
    case OCA_EV_REACTIONS:
        if (m->reactlist_open && e->message_id == m->reactlist_message)
            reactor_append(m, e->user_id, e->emoji);
        break;
    case OCA_EV_DND:
        /* A NOTIFY_PREFS frame's header: it always precedes the per-channel
         * entries, so treat it as the sync boundary and reset every channel to
         * the default level; the following OCA_EV_NOTIFY_PREF events set the
         * non-default ones. Works for both solicited and pushed syncs. */
        m->notify_default = e->op;                 /* REQ-134 */
        for (size_t i = 0; i < m->n_channels; i++) {
            m->channels[i].notify_level = m->notify_default;
            m->channels[i].muted_until_ms = 0;      /* each entry states its own (REQ-137) */
        }
        /* The DND window left this frame with REQ-136: the schedule arrives in
         * its own OCA_EV_SCHEDULE, right behind this one. */
        break;
    case OCA_EV_NOTIFY_PREF: {
        oca_channel *c = oca_model_channel(m, e->channel_id);
        /* `participant` carries follow_threads here (REQ-282): in every thread. */
        if (c) { c->notify_level = e->op; c->muted = e->status; c->follow_threads = e->participant;
                 c->muted_until_ms = e->status ? e->muted_until_ms : 0; }   /* REQ-137 */
        break;
    }
    case OCA_EV_GROUP:
        group_upsert(m, e);
        break;
    case OCA_EV_GROUP_DELETED:
        group_drop(m, e->message_id);
        break;
    case OCA_EV_GROUPS_END:
        /* A list is the whole truth: a group it did not mention was deleted
         * while this client was away. */
        for (size_t i = 0; i < m->n_groups; )
            if (m->group_gen[i] != m->groups_gen) group_drop(m, m->groups[i]->id);
            else i++;
        m->groups_gen++;
        break;
    case OCA_EV_CHANNEL_VIA_GROUP:
        if (e->channel_id != m->chanmem_channel) break;   /* a list since replaced */
        free(m->chanmem_via);
        m->chanmem_via = e->ids;
        m->n_chanmem_via = e->n_ids;
        e->ids = NULL;
        break;
    case OCA_EV_MENTION_UNRESOLVED_MORE:
        if (e->message_id != m->unresolved.message_id) break;
        m->unresolved.total = (uint16_t)e->count;
        m->unresolved.total_seq++;
        break;
    case OCA_EV_CHANNEL_GROUPS: {
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (!c) break;
        c->n_groups = e->n_groups > OCW_MAX_CHANNEL_GROUPS ? OCW_MAX_CHANNEL_GROUPS : e->n_groups;
        memcpy(c->groups, e->groups, c->n_groups * sizeof c->groups[0]);
        break;
    }
    case OCA_EV_EMOJI_BEGIN:
        m->n_cemoji = 0;                      /* the server's catalogue is the truth */
        break;
    case OCA_EV_EMOJI: {
        if (m->n_cemoji == m->cap_cemoji) {
            size_t cap = m->cap_cemoji ? m->cap_cemoji * 2 : 32;
            oca_custom_emoji *ne = realloc(m->cemoji, cap * sizeof *ne);
            if (!ne) break;
            m->cemoji = ne; m->cap_cemoji = cap;
        }
        oca_custom_emoji *ce = &m->cemoji[m->n_cemoji++];
        memset(ce, 0, sizeof *ce);
        snprintf(ce->name, sizeof ce->name, "%s", e->body ? e->body : "");
        ce->attachment_id = e->message_id;
        ce->created_by = e->user_id;
        ce->created_at = e->created_at;
        /* The old names, space-separated by the net thread. */
        for (const char *a = e->topic; a && *a && ce->n_aliases < OCW_MAX_EMOJI_ALIASES; ) {
            size_t n = strcspn(a, " ");
            if (n) snprintf(ce->aliases[ce->n_aliases++], sizeof ce->aliases[0], "%.*s", (int)n, a);
            a += n;
            while (*a == ' ') a++;
        }
        break;
    }
    case OCA_EV_SETTINGS_BEGIN:
        /* A CLIENT_SETTINGS frame start (solicited or a device-sync push). Its
         * entries follow this event and a frame may be drawn between them, so
         * the bucket is never short: each entry replaces its own as it comes,
         * and what the snapshot has not goes when it is whole. One read as
         * missing meanwhile would be written back, and answered with another
         * snapshot, for ever. */
        m->settings_gen++;
        m->settings_due = e->n_settings;
        if (!m->settings_due) settings_whole(m);
        break;
    case OCA_EV_SETTING:
        setting_upsert(m, e->author_name, e->body ? e->body : "");
        if (m->settings_due && --m->settings_due == 0) settings_whole(m);
        break;
    case OCA_EV_DRAFT:
        if (e->draft_name) named_draft_apply(m, e->draft_id, e->channel_id, e->message_id, e->server_time, e->body, e->draft_name);
        else draft_apply(m, e->channel_id, e->message_id, e->server_time, e->body, e->topic);
        break;
    case OCA_EV_THREAD_SUMMARY:
        thread_apply(m, e);
        break;
    case OCA_EV_THREADS_END:
        m->threads_loading = 0;
        for (size_t i = m->n_threads; i-- > 0; )
            if (m->threads[i].gen != m->thread_gen) {
                free(m->threads[i].preview);
                m->threads[i] = m->threads[--m->n_threads];
            }
        threads_order(m);
        break;
    case OCA_EV_SCHEDULED:
        sched_apply(m, e->message_id, e->channel_id, e->server_time, e->op,
                    e->body, e->author_name);
        break;
    case OCA_EV_SCHEDULED_END:
        for (size_t i = m->n_scheds; i-- > 0; )
            if (m->scheds[i].gen != m->sched_gen) {
                free(m->scheds[i].body);
                m->scheds[i] = m->scheds[--m->n_scheds];
            }
        break;
    case OCA_EV_DRAFTS_END:
        /* Everything the server just listed carries the current generation.
         * Anything older is a draft it did not mention — deleted elsewhere,
         * possibly while this client was not connected — so it goes. */
        for (size_t i = m->n_drafts; i-- > 0; ) {
            /* One written while signed out is not the server's to drop yet:
             * its save goes after this list. Kept once; the next list decides. */
            if (m->drafts[i].offline) { m->drafts[i].offline = 0; m->drafts[i].gen = m->draft_gen; continue; }
            if (m->drafts[i].gen != m->draft_gen) {
                free(m->drafts[i].body);
                free(m->drafts[i].recipients);
                free(m->drafts[i].name);
                m->drafts[i] = m->drafts[--m->n_drafts];
            }
        }
        break;
    case OCA_EV_AUDIT_BEGIN:
        m->n_audit = 0;              /* a page replaces whatever was shown */
        break;
    case OCA_EV_AUDIT:
        if (m->n_audit == m->cap_audit) {
            size_t nc = m->cap_audit ? m->cap_audit * 2 : 64;
            oca_audit_view *na = realloc(m->audit, nc * sizeof *na);
            if (!na) break;
            m->audit = na; m->cap_audit = nc;
        }
        m->audit[m->n_audit++] = e->audit;
        break;
    case OCA_EV_SRVALERTS:
        m->srvalerts_have = 1;
        m->srvalerts_unacked = e->count;
        m->srvalerts_current = e->srvalert_current;
        m->srvalerts_seq++;
        break;
    case OCA_EV_SRVALERT_BEGIN:
        m->n_srvalerts = 0;          /* an answer replaces the list */
        m->srvalerts_seq++;
        break;
    case OCA_EV_SRVALERT:
        if (!e->srvalert) break;
        if (m->n_srvalerts == m->cap_srvalerts) {
            size_t nc = m->cap_srvalerts ? m->cap_srvalerts * 2 : 16;
            oca_srvalert_view *na = realloc(m->srvalerts, nc * sizeof *na);
            if (!na) break;
            m->srvalerts = na; m->cap_srvalerts = nc;
        }
        m->srvalerts[m->n_srvalerts++] = *e->srvalert;
        m->srvalerts_seq++;
        break;
    case OCA_EV_STORAGE:
        m->storage = e->storage;
        m->storage_have = 1;
        set_status(m, "storage report updated");
        break;
    case OCA_EV_HEAVY_QUEUED:
        /* Something asked for waits for the daemon's memory: said once each. */
        m->heavy_queued_kind = (uint8_t)e->status;
        m->heavy_queued_id = e->message_id;
        m->heavy_queued_seq++;
        break;
    case OCA_EV_USAGE:
        if (!e->usage) break;
        m->usage = *e->usage;
        m->usage_have = 1;
        set_status(m, "usage figures updated");
        break;
    case OCA_EV_PROFILE:
        /* A display-name change (REQ-020): update the roster entry's name in place
         * (role/disabled untouched). For our own id it doubles as the change ack. */
        for (size_t i = 0; i < m->n_users; i++)
            if (m->users[i].user_id == e->user_id) {
                snprintf(m->users[i].name, sizeof m->users[i].name, "%s", e->body ? e->body : "");
                user_relabel(&m->users[i]);
                break;
            }
        if (e->user_id == m->user_id) set_status(m, "profile updated");
        break;
    case OCA_EV_READ_CURSOR: {
        /* Seen-by (REQ-090): a member read `channel_id` up to `message_id`. Our
         * own name on it is the daemon moving THIS user's position (REQ-235, mark
         * unread, from this device or another): it goes where it says, backwards
         * included, and the count follows. */
        if (e->user_id == m->user_id) { oca_model_set_read_marker(m, e->channel_id, e->message_id); break; }
        oca_channel *c = oca_model_channel(m, e->channel_id);
        if (c) reader_advance(c, e->user_id, e->message_id);
        break;
    }
    case OCA_EV_USER_UPDATED: {
        /* The answer a bulk action waits for: that one changed. */
        if (m->bulk.awaiting && e->user_id == m->bulk.awaiting_id) { m->bulk.ok++; m->bulk.awaiting = 0; }
        /* Every connection is told now, so everyone's roster marks them; the
         * status line is the ack of whoever made the change, an owner or admin. */
        user_update_role(m, e->user_id, e->status, e->op);
        uint8_t mine = OCW_ROLE_MEMBER;
        const char *nm = "";
        for (size_t i = 0; i < m->n_users; i++) {
            if (m->users[i].user_id == m->user_id) mine = m->users[i].role;
            if (m->users[i].user_id == e->user_id) nm = m->users[i].name;
        }
        if (mine != OCW_ROLE_OWNER && mine != OCW_ROLE_ADMIN && e->user_id != m->user_id) break;
        const char *what = e->op ? "removed"
                         : e->status == OCW_ROLE_OWNER ? "now owner"
                         : e->status == OCW_ROLE_ADMIN ? "now admin" : "now member";
        char buf[160];
        snprintf(buf, sizeof buf, "%s %s", nm[0] ? nm : "user", what);
        set_status(m, buf);
        break;
    }
    case OCA_EV_CREDENTIAL_RESET:
        m->reset_user_id = e->user_id;
        snprintf(m->reset_token, sizeof m->reset_token, "%s", e->body ? e->body : "");
        break;
    case OCA_EV_INVITE:
        batch_answer(m, 1, NULL);
        snprintf(m->invite_token, sizeof m->invite_token, "%s", e->body ? e->body : "");
        m->invite_role = e->op;
        m->invite_expires = e->server_time;
        m->invite_uses = e->uses;
        /* INVITE_CREATED answers the invite asked for last; one bound to an
         * address comes back with a token of zeros, which is nothing to share. */
        snprintf(m->invite_email, sizeof m->invite_email, "%s", m->invite_asked_email);
        m->invite_asked_email[0] = '\0';
        {
            char buf[sizeof m->status];
            if (m->invite_email[0])
                snprintf(buf, sizeof buf, "invitation for %.100s (%s) created", m->invite_email,
                         e->op == OCW_ROLE_ADMIN ? "admin" : "member");
            else
                snprintf(buf, sizeof buf, "invite (%s): %s",
                         e->op == OCW_ROLE_ADMIN ? "admin" : "member", m->invite_token);
            set_status(m, buf);
        }
        break;
    case OCA_EV_SIGNIN_SOURCES:
        m->signin_kinds = e->count;
        set_signin_provider(m, e->body);
        break;
    case OCA_EV_WORKSPACE_MOVED:
        /* Formatted straight into the status line, which is the one bound that
         * matters: a larger scratch buffer copied into it only moves the cut. */
        if (e->body) {
            snprintf(m->status, sizeof m->status, "This workspace has moved to %s; it is used from now on.", e->body);
            snprintf(m->moved_to, sizeof m->moved_to, "%s", e->body);
        }
        break;
    case OCA_EV_USER:
        if (e->user_system) { m->ws_sender = e->user_id; break; }
        user_upsert(m, e->user_id, e->body ? e->body : "", e->status, e->op, e->message_id);
        for (size_t i = 0; i < m->n_users; i++)
            if (m->users[i].user_id == e->user_id) { m->users[i].agent = e->user_agent; m->users[i].bot = e->user_bot; }
        /* The roster carries the profile fields now (REQ-289), so every surface
         * that shows a person can show them — the profile card included, which
         * used to say they "are not built" because only PROFILE_INFO had them and
         * it never left the person who edited them. */
        for (size_t i = 0; i < m->n_users; i++)
            if (m->users[i].user_id == e->user_id) {
                snprintf(m->users[i].title, sizeof m->users[i].title, "%s", e->pf_title);
                snprintf(m->users[i].timezone, sizeof m->users[i].timezone, "%s", e->pf_tz);
                snprintf(m->users[i].status_emoji, sizeof m->users[i].status_emoji, "%s", e->emoji);
                snprintf(m->users[i].status_text, sizeof m->users[i].status_text, "%s", e->author_name);
                snprintf(m->users[i].full_name, sizeof m->users[i].full_name, "%s", e->pf_full_name);
                snprintf(m->users[i].pronouns, sizeof m->users[i].pronouns, "%s", e->pf_pronouns);
                snprintf(m->users[i].voice_id, sizeof m->users[i].voice_id, "%s", e->pf_voice);
                snprintf(m->users[i].pronunciation, sizeof m->users[i].pronunciation, "%s", e->pf_pronunciation);
                m->users[i].ooo_start = e->ooo_start;
                m->users[i].ooo_end = e->ooo_end;
                snprintf(m->users[i].ooo_message, sizeof m->users[i].ooo_message, "%s", e->ooo_message);
                snprintf(m->users[i].email, sizeof m->users[i].email, "%s", e->ul_email);
                m->users[i].last_seen = e->ul_last_seen;
                break;
            }
        break;
    case OCA_EV_WEBHOOK_INFO:
        /* A freshly-minted webhook: the token is shown once. Record it and, if the
         * list overlay is open for this channel, add the new row (label unknown
         * until the next list refresh). */
        snprintf(m->webhook_token, sizeof m->webhook_token, "%s", e->body ? e->body : "");
        m->webhook_new_id = e->message_id;
        if (m->weblist_open && e->channel_id == m->weblist_channel)
            webhook_upsert(m, e->message_id, "", 0);
        {
            char buf[160];
            snprintf(buf, sizeof buf, "webhook #%llu token: %s",
                     (unsigned long long)e->message_id, m->webhook_token);
            set_status(m, buf);
        }
        break;
    case OCA_EV_WEBHOOK:
        if (m->weblist_open && e->channel_id == m->weblist_channel)
            webhook_upsert(m, e->message_id, e->body ? e->body : "", e->op);
        break;
    case OCA_EV_WEBHOOK_DELETED:
        webhook_remove(m, e->message_id);
        if (m->webhook_new_id == e->message_id) { m->webhook_token[0] = '\0'; m->webhook_new_id = 0; }
        set_status(m, "webhook deleted");
        break;
    case OCA_EV_SYNC_DONE:
        m->sync_done = e->message_id;
        break;
    case OCA_EV_RELEASE_NOTES:
        free(m->rn_body);
        m->rn_body = e->body ? strdup(e->body) : NULL;
        m->rn_status = (int)e->size;
        m->rn_ready = 1;
        break;
    case OCA_EV_AGENT_TOKEN:
        snprintf(m->agent_token, sizeof m->agent_token, "%s", e->body ? e->body : "");
        snprintf(m->agent_token_scopes, sizeof m->agent_token_scopes, "%s", e->topic ? e->topic : "");
        m->agent_token_agent = e->user_id;
        m->agent_token_id = e->message_id;
        break;
    case OCA_EV_OUTWH_SECRET:
        snprintf(m->outwh_secret, sizeof m->outwh_secret, "%s", e->body ? e->body : "");
        m->outwh_secret_id = e->message_id;
        break;
    case OCA_EV_APP_ROW:
        if (e->app) {
            oca_app_view *g = realloc(m->apps_next, (m->n_apps_next + 1) * sizeof *g);
            if (!g) break;
            m->apps_next = g;
            m->apps_next[m->n_apps_next++] = *e->app;
        }
        break;
    case OCA_EV_APPS_END:
        free(m->apps);
        m->apps = m->apps_next;
        m->n_apps = m->n_apps_next;
        m->apps_next = NULL;
        m->n_apps_next = 0;
        m->apps_have = 1;
        break;
    case OCA_EV_APP_OPTIONS:
        free(m->app_options);
        m->app_options = e->blocks && e->blocks[0] ? e->blocks : NULL;   /* taken from the event */
        if (m->app_options) e->blocks = NULL;
        snprintf(m->app_options_err, sizeof m->app_options_err, "%s", e->body ? e->body : "");
        m->app_options_req = e->req_id;
        break;
    case OCA_EV_APP_SECRETS:
        snprintf(m->app_bot_token, sizeof m->app_bot_token, "%s", e->body ? e->body : "");
        snprintf(m->app_level_token, sizeof m->app_level_token, "%s", e->topic ? e->topic : "");
        snprintf(m->app_signing_secret, sizeof m->app_signing_secret, "%s", e->preview ? e->preview : "");
        snprintf(m->app_client_secret, sizeof m->app_client_secret, "%s", e->blocks ? e->blocks : "");
        m->app_secrets_install = e->message_id;
        break;
    case OCA_EV_APP_HOOK:
        snprintf(m->app_hook_url, sizeof m->app_hook_url, "%s", e->body ? e->body : "");
        m->app_hook_install = e->message_id;
        break;
    case OCA_EV_APP_LINKS:
        free(m->app_links);
        m->app_links = e->links;   /* taken from the event */
        m->n_app_links = e->n_links;
        m->app_links_all = (uint8_t)e->status;
        e->links = NULL;
        e->n_links = 0;
        m->app_links_have = 1;
        break;
    case OCA_EV_APP_GRANTS:
        free(m->app_grants);
        m->app_grants = e->grants;   /* taken from the event */
        m->n_app_grants = e->n_grants;
        e->grants = NULL;
        e->n_grants = 0;
        m->app_grants_have = 1;
        break;
    case OCA_EV_APP_REFUSED:
        snprintf(m->app_refusal, sizeof m->app_refusal, "%s", e->body && *e->body ? e->body : "refused");
        break;
    case OCA_EV_APP_COMMANDS:
        free(m->app_cmds);
        m->app_cmds = e->app_cmds;                            /* the model owns them now */
        m->n_app_cmds = e->n_app_cmds;
        m->app_cmds_channel = e->channel_id;
        m->app_cmds_have = 1;
        e->app_cmds = NULL;
        break;
    case OCA_EV_EPHEMERAL:
        if (m->n_ephemerals == OCA_EPHEMERAL_MAX) {          /* the oldest goes */
            free(m->ephemerals[0].body);
            free(m->ephemerals[0].blocks);
            memmove(&m->ephemerals[0], &m->ephemerals[1], (OCA_EPHEMERAL_MAX - 1) * sizeof m->ephemerals[0]);
            m->n_ephemerals--;
        }
        m->ephemerals[m->n_ephemerals] = (oca_ephemeral){ e->message_id, e->channel_id, e->author_id, e->server_time,
                                                          e->parent_id, e->body ? e->body : strdup(""), e->blocks, "", "" };
        snprintf(m->ephemerals[m->n_ephemerals].author_name, sizeof m->ephemerals[0].author_name, "%s", e->author_name);
        snprintf(m->ephemerals[m->n_ephemerals].author_icon, sizeof m->ephemerals[0].author_icon, "%s", e->author_icon);
        m->n_ephemerals++;
        e->body = NULL;                                       /* the model owns it now */
        e->blocks = NULL;
        break;
    case OCA_EV_MESSAGE_BLOCKS: {
        /* An app's blocks, wherever its message is held, as a poll is; "" takes them away. */
        oca_channel *c = oca_model_channel(m, e->channel_id);
        for (int k = 0; k < 2; k++) {
            oca_msg *ms = k ? m->thread_msgs : c ? c->msgs : NULL;
            size_t n = k ? m->n_thread_msgs : c ? c->n_msgs : 0;
            for (size_t i = 0; ms && i < n; i++)
                if (ms[i].message_id == e->message_id) {
                    free(ms[i].blocks);
                    ms[i].blocks = e->blocks && e->blocks[0] ? strdup(e->blocks) : NULL;
                    break;
                }
        }
        break;
    }
    case OCA_EV_APP_VIEW:
        apply_app_view(m, e);
        break;
    case OCA_EV_APP_CODE:
        if (e->app) {
            m->app_code_app = *e->app;
            snprintf(m->app_code, sizeof m->app_code, "%s", e->body ? e->body : "");
            snprintf(m->app_code_redirect, sizeof m->app_code_redirect, "%s", e->topic ? e->topic : "");
            m->app_code_as_me = (uint8_t)(e->status == 1);
            m->app_code_have = 1;
        }
        break;
    case OCA_EV_APP_DELEGATES:
        free(m->app_dels);
        m->app_dels = e->dels;   /* taken from the event */
        m->n_app_dels = e->n_dels;
        e->dels = NULL;
        e->n_dels = 0;
        m->app_dels_have = 1;
        break;
    case OCA_EV_OUTWH_BEGIN:
        m->n_outwhs = 0;
        m->outwhs_have = 1;
        break;
    case OCA_EV_OUTWH_ROW:
        if (m->n_outwhs < OCW_OUTWH_LIST_MAX) {
            oca_outwh_view *o = &m->outwhs[m->n_outwhs++];
            memset(o, 0, sizeof *o);
            o->id = e->message_id;
            o->created_by = e->author_id;
            o->created_at = e->created_at;
            o->enabled = e->status;
            snprintf(o->url, sizeof o->url, "%s", e->body ? e->body : "");
            snprintf(o->events, sizeof o->events, "%s", e->topic ? e->topic : "");
            snprintf(o->reason, sizeof o->reason, "%s", e->preview ? e->preview : "");
            for (size_t i = 0; i < e->n_ids && o->n_channels < OCW_OUTWH_MAX_CHANNELS; i++)
                o->channels[o->n_channels++] = e->ids[i];
        }
        break;
    case OCA_EV_AGENT_TOKENS_BEGIN:
        m->atokens_agent = e->user_id;
        m->n_atokens = 0;
        break;
    case OCA_EV_AGENT_TOKEN_ROW:
        if (e->user_id == m->atokens_agent && m->n_atokens < OCW_AGENT_TOKEN_LIST_MAX) {
            oca_agent_token_row *t = &m->atokens[m->n_atokens++];
            t->id = e->message_id;
            t->created_by = e->author_id;
            t->created_at = e->created_at;
            t->last_used_at = e->server_time;
            snprintf(t->name, sizeof t->name, "%s", e->body ? e->body : "");
            snprintf(t->scopes, sizeof t->scopes, "%s", e->topic ? e->topic : "");
            snprintf(t->last_from, sizeof t->last_from, "%s", e->preview ? e->preview : "");
        }
        break;
    case OCA_EV_CONNECTION_REQUEST:
        m->conn_req_open = 1;
        m->conn_decided = 0;
        snprintf(m->conn_req_code, sizeof m->conn_req_code, "%s", e->preview ? e->preview : "");
        snprintf(m->conn_req_client, sizeof m->conn_req_client, "%s", e->body ? e->body : "");
        snprintf(m->conn_req_return, sizeof m->conn_req_return, "%s", e->topic ? e->topic : "");
        break;
    case OCA_EV_CONNECTION_DECIDED:
        m->conn_req_open = 0;
        m->conn_decided = e->status ? 1 : 2;
        snprintf(m->conn_decided_client, sizeof m->conn_decided_client, "%s", e->body ? e->body : "");
        set_status(m, e->status ? "AI client approved" : "AI client declined");
        break;
    case OCA_EV_CONNECTIONS_BEGIN:
        if (e->status) { m->n_all_conns = 0; m->all_conns_known = 1; }
        else m->n_my_conns = 0;
        break;
    case OCA_EV_CONNECTION_ROW: {
        oca_conn_view **arr = e->status ? &m->all_conns : &m->my_conns;
        size_t *n = e->status ? &m->n_all_conns : &m->n_my_conns;
        oca_conn_view *g = realloc(*arr, (*n + 1) * sizeof *g);
        if (!g) break;
        *arr = g;
        oca_conn_view *v = &g[(*n)++];
        memset(v, 0, sizeof *v);
        v->id = e->message_id;
        v->user_id = e->user_id;
        v->created_at = e->created_at;
        v->last_used_at = e->server_time;
        v->expires_at = e->parent_id;
        v->lifetime_days = e->count;
        snprintf(v->user_name, sizeof v->user_name, "%s", e->topic ? e->topic : "");
        snprintf(v->client_name, sizeof v->client_name, "%s", e->body ? e->body : "");
        break;
    }
    case OCA_EV_ATTACHMENT_DATA:
        if (e->op == OCW_PREVIEW_RUNG_PAGE_WIRE && e->size) { m->pdf_id = e->message_id; m->pdf_pages = (uint32_t)e->size; }
        if (e->op == OCW_PREVIEW_RUNG_PAGE_WIRE) e->message_id = OCA_PAGE_ID(e->message_id, e->parent_id);
        if (!e->body) {
            if (m->n_missing == sizeof m->missing / sizeof m->missing[0]) memmove(m->missing, m->missing + 1, --m->n_missing * sizeof m->missing[0]);
            m->missing[m->n_missing].id = e->message_id;
            m->missing[m->n_missing++].rung = (uint8_t)e->op;
            break;
        }
        /* Held until a frontend takes it. Full means nobody is taking them, and
         * then the oldest goes: a frontend asks again for what it still wants. */
        if (m->n_fetched == sizeof m->fetched / sizeof m->fetched[0]) {
            free(m->fetched[0].data);
            memmove(m->fetched, m->fetched + 1, (m->n_fetched - 1) * sizeof m->fetched[0]);
            m->n_fetched--;
        }
        m->fetched[m->n_fetched].id = e->message_id;
        m->fetched[m->n_fetched].data = (uint8_t *)e->body;
        m->fetched[m->n_fetched].len = e->count;
        m->fetched[m->n_fetched].rung = (uint8_t)e->op;
        m->n_fetched++;
        e->body = NULL;                      /* the model owns the bytes now */
        break;
    case OCA_EV_ATTACHMENT:
        /* parent_id = attachment id, server_time = size, body = filename,
         * author_name = mime, media_* for a video message. Arrives right after
         * its OCA_EV_MESSAGE. */
        attach_to_msg(m, e);
        break;
    case OCA_EV_SNIPPET_EDITED:
        snippet_replace(m, e);
        break;
    case OCA_EV_XFER:
        if (e->body) set_status(m, e->body);
        m->xfer_tag = e->xfer_tag;
        m->xfer_done = e->xfer_done;
        m->xfer_total = e->xfer_total;
        m->xfer_phase = e->op;
        note_xfer(m, e);
        break;
    case OCA_EV_MEDIA_POSTED:
        m->media_posted_tag = e->xfer_tag;
        break;
    case OCA_EV_READ_STATE:
        /* Cached history restored at startup is not "new": mark it read so a
         * relaunch doesn't show every replayed message as unread. Genuinely new
         * messages (backfilled past this mark) still count. */
        oca_model_mark_read(m, e->channel_id);
        break;
    case OCA_EV_BACKOFF:
        m->reconnect_at_ms = e->server_time;
        m->retrying = !e->server_time;
        break;
    case OCA_EV_WELCOMED:
        m->greeted = true;
        break;
    case OCA_EV_FOUND:
        m->finding = false;
        m->find_status = e->status;
        snprintf(m->host, sizeof m->host, "%s", e->body ? e->body : "");
        m->port = (int)e->count;
        break;
    case OCA_EV_DISCONNECTED:
        m->connected = false;
        m->authed = false;
        m->greeted = false;
        set_status(m, "disconnected");
        /* The daemon tells a new connection every call there is; what was
         * listed here may have ended meanwhile. */
        m->n_calls = 0;
        m->call_pending = 0;
        /* Nothing asked of the old connection will be answered now. */
        m->activity_pending = 0;
        if (m->activity_open) m->activity_loading = 0;
        /* The daemon drops a closed connection's waiting summary: it is asked
         * for again once signed in (oca_client_tick), and waits from the start. */
        if (m->summary_open && m->summary_loading) {
            m->summary_resend = 1;
            m->summary_position = -1;
        }
        /* An open who-reacted list may have gone stale meanwhile: asked for
         * again once signed in, as a reaction to its message would. */
        if (m->reactlist_open) m->reactlist_resend = 1;
        break;
    case OCA_EV_CALL_STATE:
        if (e->call) call_chat_mark(m, e->call->chat_channel, e->call->call_id);
        if (e->call) call_state_fold(m, e->call);
        if (e->call && m->in_call && m->call.call_id == e->call->call_id && !e->call->ended) {
            m->call.starter = e->call->starter;
            m->call.started_at = e->call->started_at;
            m->call.n_invited = e->call->n_invited;
            m->call.sharer = e->call->sharer;
            m->call.n_sharers = e->call->n_sharers;
            memcpy(m->call.sharers, e->call->sharers, sizeof m->call.sharers);
            m->call.from_channel = e->call->from_channel;
            m->call.chat_channel = e->call->chat_channel;
            m->call.recording = e->call->recording;
            m->call.rec_by = e->call->rec_by;
            memcpy(m->call.subject, e->call->subject, sizeof m->call.subject);
            memcpy(m->call.invited, e->call->invited, e->call->n_invited * sizeof e->call->invited[0]);
        }
        break;
    case OCA_EV_CALL_JOINED:
        if (!e->call) break;
        if (m->call_rejoining) {
            if (m->call_rejoining == e->call->call_id) m->call_back_seq++;
            m->call_rejoining = 0;
        }
        m->call_rejoin_next_ms = 0;
        if (e->op == 1) m->call_cam_seq++;              /* the camera comes back on */
        m->in_call = 1;
        m->call = *e->call;
        call_joined_note(m, e->call->call_id);
        /* What Calls home already knows of it: the joined frame carries no
         * subject or conversation. */
        const oca_call_view *known = oca_model_call(m, e->call->call_id);
        if (known) {
            m->call.from_channel = known->from_channel;
            m->call.chat_channel = known->chat_channel;
            m->call.recording = known->recording;
            m->call.rec_by = known->rec_by;
            memcpy(m->call.subject, known->subject, sizeof m->call.subject);
        }
        m->call_pending = 0;
        break;
    case OCA_EV_CALL_REJOINING:
        /* Out, for now: the view of the call is kept, to say what is coming back. */
        m->in_call = 0;
        m->call_rejoining = e->call_id;
        m->call_rejoin_next_ms = e->server_time;        /* the backoff's next try, or none */
        break;
    case OCA_EV_CALL_HISTORY:
        for (uint16_t i = 0; e->call_hist && i < e->call_hist->count; i++)
            call_chat_mark(m, e->call_hist->rows[i].chat_channel, e->call_hist->rows[i].call_id);
        if (e->call_hist) call_history_apply(m, e->call_hist);
        break;
    case OCA_EV_CALL_PAGE:
        if (e->call_page) call_chat_mark(m, e->call_page->chat_channel, e->call_page->call_id);
        if (e->call_page) { call_page_apply(m, e->call_page); e->call_page = NULL; }
        break;
    case OCA_EV_CALL_DELETED:
        call_deleted_apply(m, e->call_id, e->op, e->message_id);
        break;
    case OCA_EV_CALL_LOST:
        if (m->call_rejoining == e->call_id) {
            m->call_rejoining = 0;
            m->call_rejoin_next_ms = 0;
            memset(&m->call, 0, sizeof m->call);
            m->n_captions = 0;
            m->call_lost_seq++;
        }
        break;
    case OCA_EV_CALL_ROSTER:
        if (!e->call || !m->in_call || e->call->call_id != m->call.call_id) break;
        m->call.epoch = e->call->epoch;
        m->call.n_parts = e->call->n_parts;
        memcpy(m->call.parts, e->call->parts, e->call->n_parts * sizeof e->call->parts[0]);
        memcpy(m->call.slots, e->call->slots, e->call->n_parts * sizeof e->call->slots[0]);
        memcpy(m->call.away, e->call->away, e->call->n_parts * sizeof e->call->away[0]);
        memcpy(m->call.camera, e->call->camera, e->call->n_parts * sizeof e->call->camera[0]);
        memcpy(m->call.recorder, e->call->recorder, e->call->n_parts * sizeof e->call->recorder[0]);
        break;
    case OCA_EV_CALL_TRANSCRIPTION:
        if (!e->call || !m->in_call || e->call->call_id != m->call.call_id) break;
        if (!e->call->tr_on) m->n_captions = 0;
        m->call.tr_on = e->call->tr_on;
        m->call.tr_by = e->call->tr_by;
        m->call.n_tr_consent = e->call->n_tr_consent;
        memcpy(m->call.tr_consent, e->call->tr_consent, e->call->n_tr_consent * sizeof e->call->tr_consent[0]);
        break;
    case OCA_EV_CALL_CAPTION:
        if (!m->in_call || e->call_id != m->call.call_id || !m->call.tr_on || !e->body || !e->body[0]) break;
        if (m->n_captions == OCA_CAPTIONS) {
            memmove(&m->captions[0], &m->captions[1], (OCA_CAPTIONS - 1) * sizeof m->captions[0]);
            m->n_captions--;
        }
        m->captions[m->n_captions].speaker = e->user_id;
        m->captions[m->n_captions].at_ms = ocs_clock_mono_ms();
        {
            char *t = m->captions[m->n_captions].text;
            size_t n = strlen(e->body);
            if (n >= OCA_CAPTION_MAX) { n = OCA_CAPTION_MAX - 1; while (n && ((unsigned char)e->body[n] & 0xC0) == 0x80) n--; }
            memcpy(t, e->body, n);
            t[n] = '\0';
        }
        m->n_captions++;
        break;
    case OCA_EV_CALL_LEFT:
        if ((m->in_call || m->call_rejoining) && m->call.call_id == e->call_id) {
            m->in_call = 0;
            m->call_rejoining = 0;
            m->call_rejoin_next_ms = 0;
            memset(&m->call, 0, sizeof m->call);
            m->n_captions = 0;
        }
        break;
    case OCA_EV_CALL_ERROR:
        m->call_pending = 0;
        m->call_error = (uint16_t)e->size;
        m->call_error_seq++;
        break;
    case OCA_EV_MENTION_UNRESOLVED:
        /* REQ-287. Stored rather than shown: the model does not know what a
         * notice looks like, and the remedy differs per frontend (a confirmation
         * in the GUI, a line in the TUI). `seq` bumps per occurrence for the same
         * reason error_seq does — naming the same absent colleague in a second
         * message must not be swallowed as a repeat of the first. */
        m->unresolved.channel_id = e->channel_id;
        m->unresolved.message_id = e->message_id;
        m->unresolved.total      = 0;
        m->unresolved.can_add    = (uint8_t)(e->status & 1);
        m->unresolved.is_private = (uint8_t)((e->status & 2) ? 1 : 0);
        m->unresolved.n_peers    = e->n_peers > 9 ? 9 : e->n_peers;
        for (uint16_t i = 0; i < m->unresolved.n_peers; i++)
            m->unresolved.peers[i] = e->peers[i];
        snprintf(m->unresolved.names, sizeof m->unresolved.names, "%s",
                 e->body ? e->body : "");
        m->unresolved.seq++;
        break;
    case OCA_EV_SIGNED_OUT:
        m->signed_out = true;
        m->authed = false;
        break;
    case OCA_EV_CERT_UNTRUSTED:
        if (e->body && strlen(e->body) < sizeof m->cert_fp) {
            snprintf(m->cert_fp, sizeof m->cert_fp, "%s", e->body);
            m->cert_der_len = e->der && e->der_len <= sizeof m->cert_der ? e->der_len : 0;
            if (m->cert_der_len) memcpy(m->cert_der, e->der, m->cert_der_len);
            m->cert_changed = e->status != 0;
            m->cert_seq++;
        }
        break;
    case OCA_EV_AUTH_BROWSER:
        if (e->body && strlen(e->body) < sizeof m->signin_url) {
            snprintf(m->signin_url, sizeof m->signin_url, "%s", e->body);
            m->signin_seq++;
            set_status(m, "Waiting for your browser…");
        }
        break;
    case OCA_EV_AUTH_DEVICE:
        if (e->body && strlen(e->body) < sizeof m->device_url && e->topic && strlen(e->topic) < sizeof m->device_code) {
            snprintf(m->device_url, sizeof m->device_url, "%s", e->body);
            snprintf(m->device_code, sizeof m->device_code, "%s", e->topic);
            snprintf(m->device_fp, sizeof m->device_fp, "%s", e->preview && strlen(e->preview) == 64 ? e->preview : "");
            m->device_expires_ms = oca_model_now_ms() + (uint64_t)e->count * 1000u;
            m->device_seq++;
            set_status(m, "Waiting for the code to be entered…");
        }
        break;
    case OCA_EV_CHANNEL_MADE:
        snprintf(m->made_name, sizeof m->made_name, "%s", e->body ? e->body : "");
        m->made_channel = e->channel_id;
        m->made_code = e->err_code;
        m->made_seq++;
        break;
    case OCA_EV_SEND_REFUSED:
        /* Not sent, and not to be resent: said, and the text kept for its composer. */
        free(m->refused_text);
        m->refused_text = e->body;
        e->body = NULL;
        m->refused_channel = e->channel_id;
        m->refused_thread = e->parent_id;
        m->refused_seq++;
        if (e->preview) {
            set_status(m, e->preview);
            snprintf(m->last_error, sizeof m->last_error, "%s", e->preview);
            m->last_error_kind = OCA_CERR_REFUSED;
            m->last_error_code = e->err_code;
            m->error_seq++;
        }
        break;
    case OCA_EV_DM_EXISTS:
        m->dm_exists = e->channel_id;
        m->dm_exists_seq++;
        break;
    case OCA_EV_ERROR:
        /* ...or a refusal: that one was not changed, and the first reason kept. */
        if (m->bulk.awaiting) {
            m->bulk.failed++;
            m->bulk.awaiting = 0;
            if (!m->bulk.first_reason[0] && e->body) snprintf(m->bulk.first_reason, sizeof m->bulk.first_reason, "%s", e->body);
        }
        batch_answer(m, 0, e->body);
        m->signin_url[0] = '\0';
        m->device_url[0] = m->device_code[0] = m->device_fp[0] = '\0';
        if (e->body) {
            m->retrying = false;             /* what went wrong is what there is to say */
            set_status(m, e->body);
            snprintf(m->last_error, sizeof m->last_error, "%s", e->body);
            m->last_error_kind = e->err_kind;
            m->last_error_code = e->err_code;
            m->error_seq++;
        }
        break;
    default:
        break;
    }
}

/* ---- the sidebar (6, see model.h) ------------------------------------ */

void oca_sidebar_opts_defaults(oca_sidebar_opts *o) {
    memset(o, 0, sizeof *o);
    for (int i = 0; i < OCA_SB_SECTIONS; i++) {
        o->sort[i] = OCA_SB_SORT_AZ;
        o->filter[i] = OCA_SB_FILTER_ALL;
        o->collapsed[i] = 0;
    }
}

void oca_sidebar_opts_encode(const oca_sidebar_opts *o, char *out, size_t cap) {
    /* Appended, not inserted: an older client parses the "c:...;d:..." prefix with
     * sscanf and ignores the rest, so it keeps working against a bucket written by
     * this one. The starred section's own sort/filter/collapsed ride the same
     * scheme once anyone needs them; today only its collapse matters and it
     * defaults open. */
    int used = snprintf(out, cap, "c:%u,%u,%u;d:%u,%u,%u",
             o->sort[OCA_SB_CHANNELS], o->filter[OCA_SB_CHANNELS], o->collapsed[OCA_SB_CHANNELS],
             o->sort[OCA_SB_DMS],      o->filter[OCA_SB_DMS],      o->collapsed[OCA_SB_DMS]);
    if (used < 0 || (size_t)used >= cap) return;
    {   /* the ids are in settings of their own (oca_sidebar_ids_encode) */
        size_t at = (size_t)used;
        if (at + 8 < cap) snprintf(out + at, cap - at, ";v:2");
        size_t at2 = strlen(out);
        if (at2 + 8 < cap) snprintf(out + at2, cap - at2, ";sc:%u", o->collapsed[OCA_SB_STARRED]);
        size_t at4 = strlen(out);   /* the pins' group closed or open */
        if (at4 + 8 < cap) snprintf(out + at4, cap - at4, ";pc:%u", o->collapsed[OCA_SB_PINNED]);
    }
    /* Before the custom-section runs, whose names are free text: a ";ro:" inside a
     * name must not be mistaken for this key, so the parser reads it from the part
     * of the string ahead of the first ";u:". */
    if (o->unreads_only) {
        size_t at3 = strlen(out);
        if (at3 + 8 < cap) snprintf(out + at3, cap - at3, ";ro:1");
    }
    /* The workspace's folders this person collapsed, by number: ahead of the
     * custom sections for the same reason. */
    if (o->folder_collapsed) {
        size_t at5 = strlen(out);
        if (at5 + 12 < cap) snprintf(out + at5, cap - at5, ";fc:%u", (unsigned)o->folder_collapsed);
    }
    /* The display options, ahead of the custom sections for the same reason:
     * set, each says so; the Private channels section's sort, filter and
     * collapse beside them. */
    if (o->hide_muted || o->private_apart || o->mentions_first) {
        size_t at4 = strlen(out);
        if (at4 + 40 < cap)
            snprintf(out + at4, cap - at4, ";ho:%u,%u,%u;p:%u,%u,%u", o->hide_muted, o->private_apart, o->mentions_first,
                     o->sort[OCA_SB_PRIVATE], o->filter[OCA_SB_PRIVATE], o->collapsed[OCA_SB_PRIVATE]);
    }
    /* Custom sections, one ";u:" run each: name|sort,filter,collapsed|, where the
     * ids once followed. Appended for the same reason as everything above — an
     * older client parses the prefix it knows and ignores this. */
    for (int i = 0; i < o->n_custom; i++) {
        size_t at = strlen(out);
        if (at + strlen(o->custom[i].name) + 24 >= cap) break;
        snprintf(out + at, cap - at, ";u:%s|%u,%u,%u|", o->custom[i].name,
                 o->custom[i].sort, o->custom[i].filter, o->custom[i].collapsed);
    }
}

const char *oca_sidebar_key(int k) {
    static const char *const KEY[OCA_SB_KEYS] = { "sidebar", "sidebar.s", "sidebar.u1", "sidebar.u2", "sidebar.u3",
                                                  "sidebar.u4", "sidebar.u5", "sidebar.u6", "sidebar.u7", "sidebar.u8" };
    return k >= 0 && k < OCA_SB_KEYS ? KEY[k] : "";
}

/* Base 36: thirteen digits at most for any id, so thirty-two and their commas
 * take 447 bytes. */
void oca_sidebar_ids_encode(const oca_sidebar_opts *o, int k, char *out, size_t cap) {
    if (!cap) return;
    out[0] = '\0';
    if (k < 1 || k >= OCA_SB_KEYS || (k >= 2 && k - 2 >= o->n_custom)) return;
    const uint64_t *ids = k == 1 ? o->starred : o->custom[k - 2].ids;
    uint8_t n = k == 1 ? o->n_starred : o->custom[k - 2].n_ids;
    size_t at = 0;
    for (uint8_t i = 0; i < n; i++) {
        char d[14];
        int j = (int)sizeof d - 1;
        d[j] = '\0';
        for (uint64_t v = ids[i]; v || j == (int)sizeof d - 1; v /= 36) d[--j] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % 36];
        if (at + strlen(d + j) + 2 > cap) return;
        at += (size_t)snprintf(out + at, cap - at, "%s%s", i ? "," : "", d + j);
    }
}

void oca_sidebar_ids_parse(oca_sidebar_opts *o, int k, const char *s) {
    if (k < 1 || k >= OCA_SB_KEYS || (k >= 2 && k - 2 >= o->n_custom)) return;
    uint64_t *ids = k == 1 ? o->starred : o->custom[k - 2].ids;
    uint8_t *n = k == 1 ? &o->n_starred : &o->custom[k - 2].n_ids;
    uint8_t max = k == 1 ? OCA_SB_STARRED_MAX : OCA_SB_CUSTOM_IDS;
    *n = 0;
    while (s && *s && *n < max) {
        char *end = NULL;
        unsigned long long v = strtoull(s, &end, 36);
        if (!end || end == s) break;
        if (v) ids[(*n)++] = (uint64_t)v;
        if (*end != ',') break;
        s = end + 1;
    }
}

void oca_sidebar_opts_load(oca_sidebar_opts *o, const oca_model *m) {
    const char *v = m ? oca_model_setting(m, oca_sidebar_key(0)) : NULL;
    if (!v || !v[0] || !oca_sidebar_opts_parse(o, v)) return;
    for (int k = 1; k < OCA_SB_KEYS; k++) oca_sidebar_ids_parse(o, k, oca_model_setting(m, oca_sidebar_key(k)));
}

/* ---- the graphical client's rail -------------------------------------------- */

static int rail_known(const char *const *known, size_t n_known, const char *name, size_t len) {
    for (size_t i = 0; i < n_known; i++)
        if (known[i] && strlen(known[i]) == len && !strncmp(known[i], name, len)) return (int)i;
    return -1;
}
static int rail_has(const oca_rail_opts *o, const char *name) {
    for (uint8_t i = 0; i < o->n; i++) if (!strcmp(o->v[i].name, name)) return i;
    return -1;
}

void oca_rail_opts_default(oca_rail_opts *o, const char *const *known, size_t n_known) {
    if (!o) return;
    memset(o, 0, sizeof *o);
    for (size_t i = 0; known && i < n_known && o->n < OCA_RAIL_MAX; i++) {
        if (!known[i] || !known[i][0] || strlen(known[i]) >= OCA_RAIL_NAME) continue;
        snprintf(o->v[o->n].name, OCA_RAIL_NAME, "%s", known[i]);
        o->v[o->n].shown = 1;
        o->n++;
    }
}

void oca_rail_opts_encode(const oca_rail_opts *o, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0';
    size_t len = 0;
    for (uint8_t i = 0; o && i < o->n; i++) {
        int w = snprintf(out + len, cap - len, "%s%s%s", len ? "," : "", o->v[i].shown ? "" : "-", o->v[i].name);
        if (w < 0 || (size_t)w >= cap - len) { out[len] = '\0'; return; }
        len += (size_t)w;
    }
}

void oca_rail_opts_parse(oca_rail_opts *o, const char *s, const char *const *known, size_t n_known) {
    if (!o) return;
    oca_rail_opts r; memset(&r, 0, sizeof r);
    while (s && *s && r.n < OCA_RAIL_MAX) {
        const char *e = strchr(s, ',');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        const char *nm = s; size_t nl = n; int shown = 1;
        if (nl && *nm == '-') { shown = 0; nm++; nl--; }
        int k = nl ? rail_known(known, n_known, nm, nl) : -1;
        if (k >= 0 && rail_has(&r, known[k]) < 0) {
            snprintf(r.v[r.n].name, OCA_RAIL_NAME, "%s", known[k]);
            r.v[r.n].shown = (uint8_t)shown;
            r.n++;
        }
        if (!e) break;
        s = e + 1;
    }
    if (r.n == 0) { oca_rail_opts_default(o, known, n_known); return; }
    for (size_t i = 0; known && i < n_known && r.n < OCA_RAIL_MAX; i++)   /* what it does not name */
        if (known[i] && known[i][0] && strlen(known[i]) < OCA_RAIL_NAME && rail_has(&r, known[i]) < 0) {
            snprintf(r.v[r.n].name, OCA_RAIL_NAME, "%s", known[i]);
            r.v[r.n].shown = 1;
            r.n++;
        }
    int h = rail_has(&r, "home");                                         /* first, and shown */
    if (h > 0) {
        oca_rail_view hv = r.v[h];
        memmove(&r.v[1], &r.v[0], (size_t)h * sizeof r.v[0]);
        r.v[0] = hv;
    }
    if (h >= 0) r.v[0].shown = 1;
    *o = r;
}

/* ---- a person's channel colours --------------------------------------------- */

uint8_t oca_chan_color_of(const oca_chan_colors *c, uint64_t channel_id) {
    for (uint8_t i = 0; c && i < c->n; i++)
        if (c->v[i].channel_id == channel_id) return c->v[i].color;
    return 0;
}

/* The length of the whole encoding, its NUL left out; written into `out`
 * when `out` is not NULL (the caller has made sure it fits). */
static size_t chan_colors_write(const oca_chan_colors *c, char *out) {
    size_t len = 0;
    int groups = 0;
    for (uint8_t col = 1; col <= OCA_CHAN_COLOR_COUNT; col++) {
        int any = 0;
        for (uint8_t i = 0; i < c->n; i++) {
            if (c->v[i].color != col) continue;
            char part[32];
            int w = any ? snprintf(part, sizeof part, ",%llu", (unsigned long long)c->v[i].channel_id)
                        : snprintf(part, sizeof part, "%s%u:%llu", groups ? ";" : "", (unsigned)col,
                                   (unsigned long long)c->v[i].channel_id);
            if (w < 0) continue;
            if (out) memcpy(out + len, part, (size_t)w);
            len += (size_t)w;
            if (!any) groups++;
            any = 1;
        }
    }
    if (out) out[len] = '\0';
    return len;
}

size_t oca_chan_colors_encode(const oca_chan_colors *c, char *out, size_t cap) {
    if (out && cap) out[0] = '\0';
    if (!c) return 0;
    size_t need = chan_colors_write(c, NULL);
    if (out && need < cap) chan_colors_write(c, out);
    return need;
}

int oca_chan_color_set(oca_chan_colors *c, uint64_t channel_id, uint8_t color) {
    if (!c || !channel_id || color > OCA_CHAN_COLOR_COUNT) return OCA_CHAN_COLOR_BAD;
    oca_chan_colors t = *c;
    int at = -1;
    for (uint8_t i = 0; i < t.n; i++) if (t.v[i].channel_id == channel_id) { at = i; break; }
    if (color == 0) {
        if (at >= 0) {
            memmove(&t.v[at], &t.v[at + 1], (size_t)(t.n - 1 - at) * sizeof t.v[0]);
            t.n--;
        }
    } else if (at >= 0) {
        t.v[at].color = color;
    } else {
        if (t.n == OCA_CHAN_COLORS_MAX) return OCA_CHAN_COLOR_FULL;
        t.v[t.n].channel_id = channel_id;
        t.v[t.n].color = color;
        t.n++;
    }
    if (chan_colors_write(&t, NULL) + 1 > OCW_SETTING_VALUE_MAX) return OCA_CHAN_COLOR_TOO_LONG;
    *c = t;
    return OCA_CHAN_COLOR_OK;
}

void oca_chan_colors_parse(oca_chan_colors *c, const char *s) {
    if (!c) return;
    memset(c, 0, sizeof *c);
    if (!s) return;
    while (*s) {
        const char *end = strchr(s, ';');
        size_t n = end ? (size_t)(end - s) : strlen(s);
        const char *colon = memchr(s, ':', n);
        unsigned col = 0; int cd = 0;
        const char *p = s;
        while (p < s + n && *p >= '0' && *p <= '9' && cd < 2) { col = col * 10u + (unsigned)(*p - '0'); p++; cd++; }
        if (colon && p == colon && cd && col >= 1 && col <= OCA_CHAN_COLOR_COUNT) {
            const char *q = colon + 1, *ge = s + n;
            while (q < ge) {
                const char *ie = memchr(q, ',', (size_t)(ge - q));
                if (!ie) ie = ge;
                uint64_t id = 0; int ok = ie > q && ie - q <= 20;
                for (const char *d = q; ok && d < ie; d++) {
                    if (*d < '0' || *d > '9') ok = 0;
                    else id = id * 10u + (uint64_t)(*d - '0');
                }
                if (ok && id && !oca_chan_color_of(c, id) && c->n < OCA_CHAN_COLORS_MAX) {
                    c->v[c->n].channel_id = id;
                    c->v[c->n].color = (uint8_t)col;
                    c->n++;
                }
                q = ie + 1;
            }
        }
        if (!end) break;
        s = end + 1;
    }
}

int oca_sidebar_opts_parse(oca_sidebar_opts *o, const char *s) {
    unsigned cs, cf, cc, ds, df, dc;
    if (!s || !*s) return 0;
    if (sscanf(s, "c:%u,%u,%u;d:%u,%u,%u", &cs, &cf, &cc, &ds, &df, &dc) != 6) return 0;
    const char *v2 = strstr(s, ";v:2"), *first_u = strstr(s, ";u:");
    /* The starred list and its collapse are optional suffixes, so a bucket written
     * by an older client parses fine and simply has none. */
    o->n_starred = 0;
    const char *sp = strstr(s, ";s:");
    if (sp) {
        sp += 3;
        while (*sp && o->n_starred < OCA_SB_STARRED_MAX) {
            char *end = NULL;
            unsigned long long v = strtoull(sp, &end, 10);
            if (!end || end == sp) break;
            if (v) o->starred[o->n_starred++] = (uint64_t)v;
            if (*end != ',') break;
            sp = end + 1;
        }
    }
    const char *cp = strstr(s, ";sc:");
    if (cp) o->collapsed[OCA_SB_STARRED] = (uint8_t)(atoi(cp + 4) ? 1 : 0);
    {   /* ahead of the custom sections, whose names are free text */
        const char *pc = strstr(s, ";pc:"), *u0 = strstr(s, ";u:");
        if (pc && (!u0 || pc < u0)) o->collapsed[OCA_SB_PINNED] = (uint8_t)(atoi(pc + 4) ? 1 : 0);
    }
    {   /* Unreads only, looked for only AHEAD of the custom sections (see encode). */
        const char *ro = strstr(s, ";ro:"), *u0 = strstr(s, ";u:");
        o->unreads_only = (uint8_t)(ro && (!u0 || ro < u0) && atoi(ro + 4) ? 1 : 0);
        const char *fc = strstr(s, ";fc:");
        o->folder_collapsed = (uint16_t)(fc && (!u0 || fc < u0) ? strtoul(fc + 4, NULL, 10) & 0xFFFFu : 0);
        /* The display options, and the Private channels section's own; none:
         * all off, as for a string written before them. */
        const char *ho = strstr(s, ";ho:"), *pp = strstr(s, ";p:");
        unsigned hm = 0, pa = 0, mf = 0, ps = 0, pf = 0, pc = 0;
        if (ho && (!u0 || ho < u0)) sscanf(ho, ";ho:%u,%u,%u", &hm, &pa, &mf);
        if (pp && (!u0 || pp < u0)) sscanf(pp, ";p:%u,%u,%u", &ps, &pf, &pc);
        o->hide_muted = (uint8_t)(hm ? 1 : 0);
        o->private_apart = (uint8_t)(pa ? 1 : 0);
        o->mentions_first = (uint8_t)(mf ? 1 : 0);
        o->sort[OCA_SB_PRIVATE] = (uint8_t)(ps <= OCA_SB_SORT_UNREAD ? ps : 0);
        o->filter[OCA_SB_PRIVATE] = (uint8_t)(pf <= OCA_SB_FILTER_ACTIVE ? pf : 0);
        o->collapsed[OCA_SB_PRIVATE] = (uint8_t)(pc ? 1 : 0);
    }
    /* Custom sections. Parsed positionally within each ";u:" run; a malformed run is
     * skipped rather than aborting the whole setting, so one bad section cannot cost
     * the user their sort and filter choices as well. */
    o->n_custom = 0;
    for (const char *up = strstr(s, ";u:"); up; up = strstr(up, ";u:")) {
        up += 3;
        if (o->n_custom >= OCA_SB_CUSTOM_MAX) break;
        const char *bar = strchr(up, '|');
        if (!bar) break;
        int ci = o->n_custom;
        memset(&o->custom[ci], 0, sizeof o->custom[ci]);
        size_t nl = (size_t)(bar - up);
        if (nl >= sizeof o->custom[ci].name) nl = sizeof o->custom[ci].name - 1;
        memcpy(o->custom[ci].name, up, nl);
        o->custom[ci].name[nl] = '\0';
        unsigned cso = 0, cfl = 0, ccl = 0;
        if (sscanf(bar + 1, "%u,%u,%u", &cso, &cfl, &ccl) != 3) { up = bar + 1; continue; }
        o->custom[ci].sort      = (uint8_t)(cso <= OCA_SB_SORT_UNREAD ? cso : OCA_SB_SORT_AZ);
        o->custom[ci].filter    = (uint8_t)(cfl <= OCA_SB_FILTER_ACTIVE ? cfl : OCA_SB_FILTER_ALL);
        o->custom[ci].collapsed = (uint8_t)(ccl ? 1 : 0);
        const char *ids = strchr(bar + 1, '|');
        if (ids) {
            ids++;
            while (*ids && *ids != ';' && o->custom[ci].n_ids < OCA_SB_CUSTOM_IDS) {
                char *end = NULL;
                unsigned long long v = strtoull(ids, &end, 10);
                if (!end || end == ids) break;
                if (v) o->custom[ci].ids[o->custom[ci].n_ids++] = (uint64_t)v;
                if (*end != ',') break;
                ids = end + 1;
            }
        }
        if (o->custom[ci].name[0]) o->n_custom++;
        up = bar + 1;
    }
    /* Clamp: a bucket value can come from a newer client that knows more modes. */
    o->sort[OCA_SB_CHANNELS]      = (uint8_t)(cs <= OCA_SB_SORT_UNREAD ? cs : OCA_SB_SORT_AZ);
    o->filter[OCA_SB_CHANNELS]    = (uint8_t)(cf <= OCA_SB_FILTER_ACTIVE ? cf : OCA_SB_FILTER_ALL);
    o->collapsed[OCA_SB_CHANNELS] = (uint8_t)(cc ? 1 : 0);
    o->sort[OCA_SB_DMS]           = (uint8_t)(ds <= OCA_SB_SORT_UNREAD ? ds : OCA_SB_SORT_AZ);
    o->filter[OCA_SB_DMS]         = (uint8_t)(df <= OCA_SB_FILTER_ACTIVE ? df : OCA_SB_FILTER_ALL);
    o->collapsed[OCA_SB_DMS]      = (uint8_t)(dc ? 1 : 0);
    return v2 && (!first_u || v2 < first_u);
}

/* Render a channel's sidebar label. A DM has no name on the wire, so it is
 * titled by its peer — which is exactly why the old Win32 sidebar, which skipped
 * unnamed channels, showed no DMs at all. */
static void sb_label(const oca_model *m, const oca_channel *c, char *out, size_t cap) {
    /* A GROUP DM is titled by its people (REQ-056), the way Slack does it: names
     * rather than a made-up name, because nobody named it. EVERY participant is
     * listed, yourself included: the title states who is in the conversation, and
     * a roster that silently omits the reader disagrees with the member pane and
     * with the participant count beside it. Alphabetical, so the same group reads
     * the same way in every client and does not reshuffle when somebody posts. */
    if (c->kind == OCW_CHANNEL_KIND_DM && c->n_peers > 2) {
        const char *names[9]; int nn = 0;
        for (uint16_t i = 0; i < c->n_peers && nn < 9; i++) {
            const char *nm = oca_model_user_name(m, c->peers[i]);
            names[nn++] = (nm && nm[0]) ? nm : "someone";
        }
        for (int a = 0; a < nn; a++)
            for (int b = a + 1; b < nn; b++)
                if (strcmp(names[b], names[a]) < 0) { const char *t = names[a]; names[a] = names[b]; names[b] = t; }
        size_t at = 0;
        int shown = 0;
        for (int i = 0; i < nn; i++) {
            size_t need = strlen(names[i]) + (at ? 2 : 0);
            /* Leave room for ", +N" rather than truncating a name mid-word: a
             * half-written name reads as a different person. */
            if (at && at + need + 6 >= cap) break;
            at += (size_t)snprintf(out + at, cap - at, "%s%s", at ? ", " : "", names[i]);
            shown++;
        }
        if (shown < nn && at + 8 < cap) snprintf(out + at, cap - at, ", +%d", nn - shown);
        if (!at) snprintf(out, cap, "group message");
        return;
    }
    if (c->kind == OCW_CHANNEL_KIND_DM) {
        /* Always the account name, never "you": a self-DM's peer_id IS the user's
         * own id, so the ordinary lookup already yields the right name and the
         * special case only served to hide it. */
        const char *pn = oca_model_user_name(m, c->peer_id);
        snprintf(out, cap, "%s", (pn && pn[0]) ? pn : "direct message");
    } else {
        snprintf(out, cap, "%s", (c->name && c->name[0]) ? c->name : "channel");
    }
}

static void sb_lower(const char *in, char *out, size_t cap) {
    size_t i = 0;
    for (; in[i] && i < cap - 1; i++)
        out[i] = (char)(in[i] >= 'A' && in[i] <= 'Z' ? in[i] + 32 : in[i]);
    out[i] = '\0';
}

/* Sorting works over (timestamp, row) pairs so Recency has the field it needs;
 * the active mode is file-static because C99 qsort passes no context. */
typedef struct { uint64_t at; oca_sidebar_row row; } sb_tmp;
static uint8_t g_sb_sort;
static int sb_cmp(const void *va, const void *vb) {
    const sb_tmp *a = va, *b = vb;
    if (g_sb_sort == OCA_SB_SORT_RECENT) {
        /* Newest first; a channel the server reports no activity for (0) sinks to
         * the bottom rather than jumbling in with the rest. */
        if (a->at != b->at) return a->at > b->at ? -1 : 1;
    } else if (g_sb_sort == OCA_SB_SORT_UNREAD) {
        int au = a->row.unread > 0, bu = b->row.unread > 0;
        if (au != bu) return bu - au;
    }
    return strcmp(a->row.label, b->row.label);   /* A-Z, and the tiebreak for both */
}

static int sb_pin_cmp(const void *va, const void *vb) {
    const sb_tmp *a = va, *b = vb;
    return a->at < b->at ? -1 : a->at > b->at;
}

int oca_sidebar_is_starred(const oca_sidebar_opts *o, uint64_t channel_id) {
    if (!o || !channel_id) return 0;
    for (uint8_t i = 0; i < o->n_starred; i++)
        if (o->starred[i] == channel_id) return 1;
    return 0;
}

int oca_sidebar_toggle_star(oca_sidebar_opts *o, uint64_t channel_id) {
    if (!o || !channel_id) return 0;
    for (uint8_t i = 0; i < o->n_starred; i++)
        if (o->starred[i] == channel_id) {
            memmove(&o->starred[i], &o->starred[i + 1],
                    (size_t)(o->n_starred - i - 1) * sizeof o->starred[0]);
            o->n_starred--;
            return 1;
        }
    if (o->n_starred >= OCA_SB_STARRED_MAX) return 0;   /* full: refuse, do not evict */
    o->starred[o->n_starred++] = channel_id;
    return 1;
}

int oca_sb_custom_index(int section) {
    if (section < OCA_SB_CUSTOM_BASE) return -1;
    int i = section - OCA_SB_CUSTOM_BASE;
    return (i < (int)OCA_SB_CUSTOM_MAX) ? i : -1;
}

int oca_sb_folder_index(int section) {
    if (section < OCA_SB_FOLDER_BASE) return -1;
    int i = section - OCA_SB_FOLDER_BASE;
    return (i < (int)OCA_SB_FOLDER_MAX) ? i : -1;
}

int oca_model_sidebar_folders(const oca_model *m, oca_sb_folder *out, int cap) {
    int n = 0;
    for (int k = 1; m && out && k <= (int)OCA_SB_FOLDER_MAX && n < cap; k++) {
        char key[32], v[1024];
        snprintf(key, sizeof key, "sidebar_folder_%d", k);
        if (!oca_model_workspace_setting(m, key, v, sizeof v)) continue;
        char *colon = strchr(v, ':');
        if (!colon || colon == v) continue;
        oca_sb_folder *f = &out[n];
        memset(f, 0, sizeof *f);
        snprintf(f->name, sizeof f->name, "%.*s", (int)(colon - v), v);
        for (char *p = colon + 1; *p && f->n_ids < OCA_SB_FOLDER_IDS; ) {
            char *end = NULL;
            unsigned long long id = strtoull(p, &end, 10);
            if (end == p) break;
            if (id) f->ids[f->n_ids++] = (uint64_t)id;
            p = *end == ',' ? end + 1 : end;
        }
        f->number = (uint8_t)k;
        if (f->n_ids) n++;
    }
    return n;
}

uint8_t oca_sb_sort_of(const oca_sidebar_opts *o, int section) {
    if (!o) return OCA_SB_SORT_AZ;
    int ci = oca_sb_custom_index(section);
    if (ci >= 0) return o->custom[ci].sort;
    return (section >= 0 && section < OCA_SB_SECTIONS) ? o->sort[section] : OCA_SB_SORT_AZ;
}
uint8_t oca_sb_filter_of(const oca_sidebar_opts *o, int section) {
    if (!o) return OCA_SB_FILTER_ALL;
    int ci = oca_sb_custom_index(section);
    if (ci >= 0) return o->custom[ci].filter;
    return (section >= 0 && section < OCA_SB_SECTIONS) ? o->filter[section] : OCA_SB_FILTER_ALL;
}
uint8_t oca_sb_collapsed_of(const oca_sidebar_opts *o, int section) {
    if (!o) return 0;
    int ci = oca_sb_custom_index(section);
    if (ci >= 0) return o->custom[ci].collapsed;
    int fi = oca_sb_folder_index(section);
    if (fi >= 0) return (uint8_t)((o->folder_collapsed >> fi) & 1u);
    return (section >= 0 && section < OCA_SB_SECTIONS) ? o->collapsed[section] : 0;
}
void oca_sb_set_sort(oca_sidebar_opts *o, int section, uint8_t v) {
    if (!o || v > OCA_SB_SORT_UNREAD) return;
    int ci = oca_sb_custom_index(section);
    if (ci >= 0) { if (ci < o->n_custom) o->custom[ci].sort = v; return; }
    if (section >= 0 && section < OCA_SB_SECTIONS) o->sort[section] = v;
}
void oca_sb_set_filter(oca_sidebar_opts *o, int section, uint8_t v) {
    if (!o || v > OCA_SB_FILTER_ACTIVE) return;
    int ci = oca_sb_custom_index(section);
    if (ci >= 0) { if (ci < o->n_custom) o->custom[ci].filter = v; return; }
    if (section >= 0 && section < OCA_SB_SECTIONS) o->filter[section] = v;
}
void oca_sb_set_collapsed(oca_sidebar_opts *o, int section, uint8_t v) {
    if (!o) return;
    v = v ? 1 : 0;
    int ci = oca_sb_custom_index(section);
    if (ci >= 0) { if (ci < o->n_custom) o->custom[ci].collapsed = v; return; }
    int fi = oca_sb_folder_index(section);
    if (fi >= 0) { if (v) o->folder_collapsed |= (uint16_t)(1u << fi); else o->folder_collapsed &= (uint16_t)~(1u << fi); return; }
    if (section >= 0 && section < OCA_SB_SECTIONS) o->collapsed[section] = v;
}

/* Names round-trip through ONE flat setting string, so the separators that string
 * uses cannot survive inside a name. Stripped rather than rejected: the user asked
 * for a section called "Work; urgent" and should get one, not an error dialog about
 * an encoding they cannot see. */
static void sb_clean_name(const char *in, char *out, size_t cap) {
    size_t n = 0;
    for (; in && *in && n + 1 < cap; in++) {
        unsigned char c = (unsigned char)*in;
        if (c < 0x20 || c == ';' || c == ':' || c == ',' || c == '|') continue;
        out[n++] = (char)c;
    }
    /* Trailing spaces would make two sections look identical. */
    while (n && out[n - 1] == ' ') n--;
    out[n] = '\0';
}

int oca_sidebar_section_add(oca_sidebar_opts *o, const char *name) {
    if (!o || o->n_custom >= OCA_SB_CUSTOM_MAX) return -1;
    char clean[OCA_SB_NAME_MAX];
    sb_clean_name(name, clean, sizeof clean);
    if (!clean[0]) return -1;
    int i = o->n_custom++;
    memset(&o->custom[i], 0, sizeof o->custom[i]);
    snprintf(o->custom[i].name, sizeof o->custom[i].name, "%s", clean);
    return i;
}

void oca_sidebar_section_rename(oca_sidebar_opts *o, int idx, const char *name) {
    if (!o || idx < 0 || idx >= o->n_custom) return;
    char clean[OCA_SB_NAME_MAX];
    sb_clean_name(name, clean, sizeof clean);
    if (!clean[0]) return;                 /* a nameless section is unclickable */
    snprintf(o->custom[idx].name, sizeof o->custom[idx].name, "%s", clean);
}

void oca_sidebar_section_remove(oca_sidebar_opts *o, int idx) {
    if (!o || idx < 0 || idx >= o->n_custom) return;
    for (int i = idx; i + 1 < o->n_custom; i++) o->custom[i] = o->custom[i + 1];
    o->n_custom--;
    memset(&o->custom[o->n_custom], 0, sizeof o->custom[0]);
}

int oca_sidebar_section_of(const oca_sidebar_opts *o, uint64_t channel_id) {
    if (!o || !channel_id) return -1;
    for (int i = 0; i < o->n_custom; i++)
        for (uint8_t k = 0; k < o->custom[i].n_ids; k++)
            if (o->custom[i].ids[k] == channel_id) return i;
    return -1;
}

int oca_sidebar_assign(oca_sidebar_opts *o, uint64_t channel_id, int idx) {
    if (!o || !channel_id) return 0;
    int changed = 0, cur = oca_sidebar_section_of(o, channel_id);
    if (cur == idx) return 0;
    if (idx >= 0 && idx < o->n_custom && o->custom[idx].n_ids >= OCA_SB_CUSTOM_IDS) return 0;   /* full: it stays where it is */
    if (cur >= 0) {                        /* out of the old one first: at most one */
        for (uint8_t k = 0; k < o->custom[cur].n_ids; k++)
            if (o->custom[cur].ids[k] == channel_id) {
                memmove(&o->custom[cur].ids[k], &o->custom[cur].ids[k + 1],
                        (size_t)(o->custom[cur].n_ids - k - 1) * sizeof o->custom[cur].ids[0]);
                o->custom[cur].n_ids--;
                changed = 1;
                break;
            }
    }
    if (idx < 0 || idx >= o->n_custom) return changed;
    o->custom[idx].ids[o->custom[idx].n_ids++] = channel_id;
    return 1;
}

uint64_t oca_model_custom_emoji(const oca_model *m, const char *name) {
    if (!m || !name || !name[0]) return 0;
    for (size_t i = 0; i < m->n_cemoji; i++)
        if (strcmp(m->cemoji[i].name, name) == 0) return m->cemoji[i].attachment_id;
    /* An old name a rename kept still shows the image (REQ-072). */
    for (size_t i = 0; i < m->n_cemoji; i++)
        for (uint8_t k = 0; k < m->cemoji[i].n_aliases; k++)
            if (strcmp(m->cemoji[i].aliases[k], name) == 0) return m->cemoji[i].attachment_id;
    return 0;
}

void oca_model_dm_title(const oca_model *m, const oca_channel *c, char *out, size_t cap) {
    if (!m || !c || !out || !cap) return;
    sb_label(m, c, out, cap);
}

/* A workspace folder's rows, in the operator's order (their position in `at`). */
static int sb_pos_cmp(const void *va, const void *vb) {
    const sb_tmp *a = va, *b = vb;
    return a->at < b->at ? -1 : a->at > b->at;
}

size_t oca_model_sidebar(const oca_model *m, const oca_sidebar_opts *o,
                        oca_sidebar_row *out, size_t cap) {
    if (!m || !o || !out || cap == 0) return 0;
    size_t n = 0;

    /* STARRED first on screen, then Channels, then DMs — Slack's order. The enum
     * numbers the sections for storage; this array decides what the eye sees, so
     * adding a section does not renumber anyone's saved preferences. */
    /* Starred, then the user's own sections in their order, then Channels, then
     * DMs. Built as a list rather than a fixed array because the middle is now
     * variable-length. */
    /* The workspace's pins, in its order (pinned_channels: ids). */
    uint64_t pins[12];
    int n_pins = 0;
    {
        char v[300] = "";
        if (oca_model_workspace_setting(m, "pinned_channels", v, sizeof v))
            for (char *p = v; *p && n_pins < 12; ) {
                char *end = NULL;
                unsigned long long id = strtoull(p, &end, 10);
                if (end == p) break;
                if (id) pins[n_pins++] = (uint64_t)id;
                p = *end == ',' ? end + 1 : end;
            }
    }
    int order[OCA_SB_SECTIONS + OCA_SB_CUSTOM_MAX + OCA_SB_FOLDER_MAX];
    int n_order = 0;
    if (n_pins) order[n_order++] = OCA_SB_PINNED;
    order[n_order++] = OCA_SB_STARRED;
    for (int i = 0; i < o->n_custom; i++) order[n_order++] = OCA_SB_CUSTOM_BASE + i;
    /* The workspace's folders (REQ-234), after the person's own sections. */
    static oca_sb_folder folders[OCA_SB_FOLDER_MAX];
    int n_folders = oca_model_sidebar_folders(m, folders, (int)OCA_SB_FOLDER_MAX);
    for (int i = 0; i < n_folders; i++) order[n_order++] = OCA_SB_FOLDER_BASE + i;
    order[n_order++] = OCA_SB_CHANNELS;
    if (o->private_apart) order[n_order++] = OCA_SB_PRIVATE;
    order[n_order++] = OCA_SB_DMS;

    for (int oi = 0; oi < n_order; oi++) {
        int sec = order[oi];
        int cidx = oca_sb_custom_index(sec);
        int fidx = oca_sb_folder_index(sec);
        /* Collect this section's rows, with the timestamp alongside for sorting. */
        sb_tmp *tmp = calloc(m->n_channels + 1, sizeof *tmp);
        size_t tn = 0, total = 0;
        for (size_t i = 0; tmp && i < m->n_channels; i++) {
            const oca_channel *c = &m->channels[i];
            if (c->forgotten) continue;   /* an encrypted DM put away (PRIVATE-DM.md), a private channel left */
            if (c->closed) continue;      /* a DM closed, until a message or an open brings it back */
            if (c->call_id) continue;               /* a call's chat: reached from the call (CALLS.md §1) */
            int is_dm = (c->kind == OCW_CHANNEL_KIND_DM);
            int starred = oca_sidebar_is_starred(o, c->channel_id);
            int inbox = oca_sidebar_section_of(o, c->channel_id);   /* custom, or -1 */
            int pin = -1;   /* its place among the pins: a public channel only */
            for (int k = 0; k < n_pins && pin < 0 && !is_dm && c->is_public; k++) if (pins[k] == c->channel_id) pin = k;
            if (sec == OCA_SB_PINNED) {
                if (pin < 0) continue;
            } else if (pin >= 0) continue;   /* pinned: there alone, before any other rule */
            /* The first of the workspace's folders it is in, and where: a public
             * channel only, and only when the person has not placed it themselves. */
            int folder = -1, fpos = 0;
            for (int fi = 0; fi < n_folders && folder < 0 && !is_dm && c->is_public; fi++)
                for (uint8_t k = 0; k < folders[fi].n_ids; k++)
                    if (folders[fi].ids[k] == c->channel_id) { folder = fi; fpos = k; break; }
            /* A conversation appears ONCE. Starred lifts it out of everything; a
             * custom section lifts it out of Channels/DMs. Starred wins when it is
             * in both, because two lift-it-out rules need a precedence. */
            if (sec == OCA_SB_PINNED) {
                /* the pins' own, taken above */
            } else if (sec == OCA_SB_STARRED) {
                if (!starred) continue;
            } else if (cidx >= 0) {
                if (starred || inbox != cidx) continue;
            } else if (fidx >= 0) {
                if (starred || inbox >= 0 || folder != fidx) continue;
            } else {
                if (starred || inbox >= 0 || folder >= 0) continue;
                if ((sec == OCA_SB_DMS) != is_dm) continue;
                /* Private channels apart: theirs, and not Channels'. */
                int priv = !is_dm && !c->is_public;
                if (sec == OCA_SB_PRIVATE && !priv) continue;
                if (sec == OCA_SB_CHANNELS && o->private_apart && priv) continue;
            }
            /* Hide muted: out, but the one open. */
            if (o->hide_muted && c->muted && c->channel_id != o->keep_id) continue;
            /* A named channel the user has not joined is browsable, not listed. */
            if (!is_dm && (!c->name || !c->name[0])) continue;
            total++;

            char label[96];
            sb_label(m, c, label, sizeof label);

            if (o->find[0]) {                     /* match the LABEL, not the name */
                char low[96]; sb_lower(label, low, sizeof low);
                if (!strstr(low, o->find)) continue;
            }
            /* Unread by the badge's rule (oca_model_badge): a muted conversation has
             * none, whatever was counted before the mute was known, or "next
             * unread" and the unread filters went where the sidebar shows nothing. */
            int sb_unread = c->muted ? 0 : c->unread;
            if (oca_sb_filter_of(o, sec) == OCA_SB_FILTER_UNREAD && sb_unread <= 0) continue;
            if (o->unreads_only && sb_unread <= 0 && c->channel_id != o->keep_id) continue;
            if (oca_sb_filter_of(o, sec) == OCA_SB_FILTER_ACTIVE) {
                /* Channels: joined ones. DMs: a peer who is not offline.
                 *
                 * A GROUP DM (REQ-056) has no single peer — peer_id is 0 — so the
                 * 1:1 test read it as "offline" and the filter hid every group
                 * conversation. "Active" means somebody in it is around, so for a
                 * group that is ANY participant but you. */
                if (is_dm && c->n_peers > 2) {
                    int any = 0;
                    for (uint16_t k = 0; k < c->n_peers && !any; k++) {
                        if (c->peers[k] == m->user_id) continue;
                        if (oca_model_presence_of(m, c->peers[k]) != OCW_PRESENCE_OFFLINE) any = 1;
                    }
                    if (!any) continue;
                } else if (is_dm) {
                    if (oca_model_presence_of(m, c->peer_id) == OCW_PRESENCE_OFFLINE) continue;
                } else if (!c->joined) continue;
            }

            tmp[tn].at = sec == OCA_SB_PINNED ? (uint64_t)pin : fidx >= 0 ? (uint64_t)fpos : c->last_message_at;
            tmp[tn].row.is_header  = 0;
            tmp[tn].row.section    = (uint8_t)sec;
            tmp[tn].row.channel_id = c->channel_id;
            snprintf(tmp[tn].row.label, sizeof tmp[tn].row.label, "%s", label);
            tmp[tn].row.is_private = (uint8_t)(!is_dm && !c->is_public && c->kind != OCW_CHANNEL_KIND_SEARCH);
            /* A search channel's badge is off: a broad query would light it
             * for everything (SEARCH-CHANNELS.md). */
            tmp[tn].row.is_search  = (uint8_t)(c->kind == OCW_CHANNEL_KIND_SEARCH);
            if (tmp[tn].row.is_search) sb_unread = 0;
            /* Slack renders the self-DM as "Dana Example  you" — the account
             * name, with a dimmed tag after it. The core flags it; each frontend
             * draws the tag in its own dim style. */
            tmp[tn].row.is_self    = (uint8_t)(is_dm && c->peer_id == m->user_id);
            tmp[tn].row.peer_id    = is_dm ? c->peer_id : 0;
            tmp[tn].row.joined     = c->joined;
            tmp[tn].row.unread     = sb_unread;
            tn++;
        }

        if (tn > 1 && sec == OCA_SB_PINNED) qsort(tmp, tn, sizeof *tmp, sb_pin_cmp);   /* the workspace's order */
        else if (tn > 1 && fidx >= 0) qsort(tmp, tn, sizeof *tmp, sb_pos_cmp);   /* the folder's own order */
        else if (tn > 1) { g_sb_sort = oca_sb_sort_of(o, sec); qsort(tmp, tn, sizeof *tmp, sb_cmp); }
        /* Mentions first: those with something about you to the front, each
         * group in the section's own order. Not where the workspace set the
         * order: its pins and its folders. */
        if (o->mentions_first && tn > 1 && sec != OCA_SB_PINNED && fidx < 0) {
            sb_tmp *re = malloc(tn * sizeof *re);
            if (re) {
                size_t k = 0;
                for (int pass = 0; pass < 2; pass++)
                    for (size_t i = 0; i < tn; i++) {
                        const oca_channel *pc = oca_model_channel((oca_model *)m, tmp[i].row.channel_id);
                        int about = pc && !pc->muted && pc->priority_unread > 0;
                        if (about == (pass == 0)) re[k++] = tmp[i];
                    }
                memcpy(tmp, re, tn * sizeof *re);
                free(re);
            }
        }

        /* Starred vanishes entirely when nothing is starred. It is the one
         * section that is purely DERIVED — it exists because you starred
         * something — so with nothing in it there is nothing to open and no
         * reason to spend a row saying so. The others earn their empty state: a
         * custom section was created deliberately and has to stay visible to be
         * managed or removed, and an empty Channels or Direct messages is
         * information about the workspace rather than clutter.
         *
         * `total` and not `tn`: tn is what survived the find box and the
         * unread/active filter, and a section disappearing because you typed in
         * the filter would be a different behaviour — and a confusing one. */
        if ((sec == OCA_SB_STARRED || sec == OCA_SB_PINNED || sec == OCA_SB_PRIVATE) && total == 0) { free(tmp); continue; }
        if (fidx >= 0 && total == 0) { free(tmp); continue; }   /* a folder with nothing of yours in it */

        /* Header first — a collapsed or empty section must stay openable. */
        if (n < cap) {
            oca_sidebar_row *h = &out[n++];
            memset(h, 0, sizeof *h);
            h->is_header = 1;
            h->section = (uint8_t)sec;
            snprintf(h->label, sizeof h->label, "%s",
                     cidx >= 0             ? o->custom[cidx].name :
                     sec == OCA_SB_PINNED   ? "Pinned" :
                     fidx >= 0             ? folders[fidx].name :
                     sec == OCA_SB_STARRED  ? "Starred" :
                     sec == OCA_SB_PRIVATE  ? "Private channels" :
                     sec == OCA_SB_CHANNELS ? "Channels" : "Direct messages");
            h->section_total = (int)total;
        }
        if (!oca_sb_collapsed_of(o, sec))
            for (size_t i = 0; i < tn && n < cap; i++) out[n++] = tmp[i].row;
        free(tmp);
    }
    return n;
}

uint32_t oca_minutes_until_local(int now_hour, int now_min, int hh, int mm, int force_tomorrow) {
    int delta = (hh * 60 + mm) - (now_hour * 60 + now_min);
    if (force_tomorrow || delta <= 0) delta += 24 * 60;
    return (uint32_t)delta;
}

int oca_model_may_post(const oca_model *m, uint64_t channel_id) {
    if (!m) return 0;
    const oca_channel *c = oca_model_channel((oca_model *)m, channel_id);
    if (!c || c->post_policy != OCW_POST_MANAGERS) return 1;
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == m->user_id && m->users[i].role >= OCW_ROLE_ADMIN) return 1;
    for (uint16_t i = 0; i < c->n_managers; i++) if (c->managers[i] == m->user_id) return 1;
    return 0;
}

int oca_model_may_call(const oca_model *m, uint64_t channel_id) {
    if (!m) return 0;
    const oca_channel *c = oca_model_channel((oca_model *)m, channel_id);
    if (!c || c->kind == OCW_CHANNEL_KIND_DM || c->call_policy == OCW_CALLS_EVERYONE) return 1;
    if (c->call_policy == OCW_CALLS_NOBODY) return 0;
    for (size_t i = 0; i < m->n_users; i++)
        if (m->users[i].user_id == m->user_id && m->users[i].role >= OCW_ROLE_ADMIN) return 1;
    for (uint16_t i = 0; i < c->n_managers; i++) if (c->managers[i] == m->user_id) return 1;
    return 0;
}

int oca_model_dmconv_agreed(const oca_model *m, uint64_t channel_id, uint64_t user_id) {
    const oca_channel *c = m ? oca_model_channel((oca_model *)m, channel_id) : NULL;
    for (uint8_t i = 0; c && c->dmc_proposer && i < c->dmc_n; i++) if (c->dmc_agreed[i] == user_id) return 1;
    return 0;
}

int oca_model_may_email(const oca_model *m, const char *a) {
    char v[8] = "";
    const char *at = strchr(a, '@');
    if (!m || !at || at == a || !strchr(at, '.') || at[1] == '.' || strpbrk(a, " ,;<>\"") || strchr(at + 1, '@') || a[strlen(a) - 1] == '.') return 0;
    return (m->email.levels & OCW_EMAIL_PROVIDER) && m->mail_mine.sources && oca_model_workspace_setting(m, "email_external", v, sizeof v) && !strcmp(v, "on");
}

const oca_channel *oca_model_email_with(const oca_model *m, const char *address) {
    char topic[300];
    snprintf(topic, sizeof topic, "Email with %s", address);
    for (size_t i = 0; m && i < m->n_channels; i++) {
        const oca_channel *c = &m->channels[i];
        if (c->joined && !c->archived && c->topic && strcasecmp(c->topic, topic) == 0) return c;
    }
    return NULL;
}

const oca_app_cmd *oca_model_command_match(const oca_model *m, uint64_t channel_id, const char *text) {
    if (!m || !text || text[0] != '/' || !m->app_cmds_have || m->app_cmds_channel != channel_id) return NULL;
    size_t n = strcspn(text + 1, " \t\n");
    if (!n) return NULL;
    const char *tok = text + 1;
    const char *slash = memchr(tok, '/', n);
    for (size_t i = 0; i < m->n_app_cmds; i++) {
        const oca_app_cmd *a = &m->app_cmds[i];
        if (a->kind != OCW_APP_RUN_COMMAND) continue;
        size_t kl = strlen(a->app_key), nl = strlen(a->name);
        if (slash) {
            if ((size_t)(slash - tok) == kl && memcmp(tok, a->app_key, kl) == 0 && n - kl - 1 == nl && memcmp(slash + 1, a->name, nl) == 0)
                return a;
        } else if (a->alias && n == nl && memcmp(tok, a->name, nl) == 0) return a;
    }
    return NULL;
}
