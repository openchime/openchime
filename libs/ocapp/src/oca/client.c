/*
 * OpenChime client — the app-core facade (ARCH-74). See client.h.
 */

#include "ocs/clock.h"
#include "oca/client.h"

#include "oca/wellknown.h"   /* the published fingerprint, as bytes (ARCH-10) */

#include "oca/event.h"
#include "oca/lookup.h"
#include "oca/net.h"
#include "oca/queue.h"
#include "ocw/protocol.h"   /* the OCW_NOTIFY_* levels are wire constants */

#include "ocs/port.h"    /* ocs_localtime_r */

#include <ctype.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* A tag for a transfer that has no attachment id yet. The high bit keeps it
 * apart from every attachment id, which is what a download's tag is. */
static uint64_t next_xfer_tag(void) {
    static uint64_t n;
    return (1ull << 63) | ++n;   /* the UI thread is the only caller */
}


/* A setting changed here and not seen stored yet. */
typedef struct {
    char key[OCW_SETTING_KEY_MAX + 1];
    char was[OCW_SETTING_VALUE_MAX + 1], value[OCW_SETTING_VALUE_MAX + 1];   /* "" is none */
    uint8_t due;       /* from the client before: to be sent once the settings are here */
    uint8_t again;     /* sent again: shown as changed until it is stored */
} unsaved;

struct oca_client {
    oca_net  *net;
    oca_queue events;   /* net -> UI (oca_ev) */
    oca_queue cmds;     /* UI -> net (oca_cmd) */
    oca_model model;
    uint32_t next_req; /* SUMMARIZE's request ids; the UI thread's alone */
    unsaved  *un;      /* the UI thread's alone, as all of it */
    size_t    n_un, cap_un;
    uint32_t  un_gen;  /* the snapshot they were last held against */
    char     *un_name;
    void    (*un_keep)(const char *name, const char *text);
};




oca_client *oca_client_start_verified(const char *workspace_key, const char *host, int port,
                                    const char *cred, const char *store_path, ocp_secret *secret,
                                    int remember, const char *published_fingerprint) {
    return oca_client_start_signin(workspace_key, host, port, cred, NULL, NULL, store_path, secret,
                                  remember, published_fingerprint);
}

static oca_client *client_start(const char *workspace_key, const char *host, int port,
                               const char *cred, const char *source_id, const char *invite, int device,
                               int reset, const oca_signin_result *result,
                               const char *store_path, ocp_secret *secret,
                               int remember, const char *published_fingerprint, int stepped, const char *find);

oca_client *oca_client_start_named(const char *workspace_key, const char *workspace, const char *store_path,
                                   ocp_secret *secret, int remember) {
    return client_start(workspace_key, "", 0, "", NULL, NULL, 0, 0, NULL, store_path, secret, remember, NULL, 0, workspace);
}

oca_client *oca_client_start_device(const char *workspace_key, const char *host, int port,
                                  const char *store_path, ocp_secret *secret,
                                  int remember, const char *published_fingerprint) {
    return client_start(workspace_key, host, port, "", OCW_SOURCE_ID_LOCAL, NULL, 1, 0, NULL, store_path, secret,
                        remember, published_fingerprint, 0, NULL);
}

oca_client *oca_client_start_signin(const char *workspace_key, const char *host, int port,
                                  const char *cred, const char *source_id, const char *invite,
                                  const char *store_path, ocp_secret *secret,
                                  int remember, const char *published_fingerprint) {
    return client_start(workspace_key, host, port, cred, source_id, invite, 0, 0, NULL, store_path, secret,
                        remember, published_fingerprint, 0, NULL);
}

oca_client *oca_client_start_signin_result(const char *workspace_key, const char *host, int port,
                                         const oca_signin_result *result,
                                         const char *store_path, ocp_secret *secret,
                                         int remember, const char *published_fingerprint) {
    return client_start(workspace_key, host, port, "", result ? result->source_id : NULL, NULL, 0, 0, result,
                        store_path, secret, remember, published_fingerprint, 0, NULL);
}

oca_client *oca_client_start_reset(const char *workspace_key, const char *host, int port, const char *reset,
                                 const char *store_path, ocp_secret *secret,
                                 int remember, const char *published_fingerprint) {
    return client_start(workspace_key, host, port, "", OCW_SOURCE_ID_LOCAL, reset, 0, 1, NULL, store_path, secret,
                        remember, published_fingerprint, 0, NULL);
}

/* A named workspace's server, for its net thread: looked up on a thread of its
 * own, so a stop ends the wait at once. */
static oca_resolve_status find_server(const char *workspace, oca_endpoint *out, const atomic_int *stop) {
    oca_lookup *l = oca_lookup_start(workspace, 0, NULL);
    const oca_lookup_result *r = NULL;
    while (l && !atomic_load(stop) && !(r = oca_lookup_done(l))) ocs_sleep_us(2000);
    oca_resolve_status st = r ? r->status : OCA_RESOLVE_NOT_FOUND;
    if (r) *out = r->ep;
    oca_lookup_end(l);
    return st;
}

static oca_client *client_start(const char *workspace_key, const char *host, int port,
                               const char *cred, const char *source_id, const char *invite, int device,
                               int reset, const oca_signin_result *result,
                               const char *store_path, ocp_secret *secret,
                               int remember, const char *published_fingerprint, int stepped, const char *find) {
    oca_client *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    oca_queue_init(&c->events);
    oca_queue_init(&c->cmds);
    oca_model_init(&c->model);
    /* Text that is not a fingerprint is treated as none: a pin half-read is not
     * a weaker check, it is a different one (oca_wellknown_fingerprint_bytes). */
    unsigned char pin[OCN_TLS_FINGERPRINT_LEN];
    int have = published_fingerprint && published_fingerprint[0] &&
               oca_wellknown_fingerprint_bytes(published_fingerprint, pin) == 0;
#ifndef OC_TEST_SEAMS
    (void)stepped;
#endif
    c->model.finding = find != NULL;
    c->net =
#ifdef OC_TEST_SEAMS
             stepped ? oca_net_seam_start_stepped(workspace_key, host, port, result, device, store_path, secret,
                                                 !remember, have ? pin : NULL, &c->events, &c->cmds) :
#endif
             find ? oca_net_start_named(workspace_key, find, find_server, store_path, secret, !remember, &c->events, &c->cmds) :
             device ? oca_net_start_device(workspace_key, host, port, store_path, secret, !remember,
                                          have ? pin : NULL, &c->events, &c->cmds)
           : reset  ? oca_net_start_reset(workspace_key, host, port, invite, store_path, secret, !remember,
                                         have ? pin : NULL, &c->events, &c->cmds)
           : result  ? oca_net_start_signin_result(workspace_key, host, port, result, store_path, secret,
                                                 !remember, have ? pin : NULL, &c->events, &c->cmds)
                    : oca_net_start_signin(workspace_key, host, port, cred, source_id, invite, store_path, secret,
                                          !remember, have ? pin : NULL, &c->events, &c->cmds);
    if (!c->net) {
        oca_queue_destroy(&c->events);
        oca_queue_destroy(&c->cmds);
        oca_model_free(&c->model);
        free(c);
        return NULL;
    }
    return c;
}

#ifdef OC_TEST_SEAMS
oca_client *oca_client_seam_start_stepped(const char *workspace_key, const char *host, int port,
                                   const oca_signin_result *result, int device,
                                   const char *store_path, ocp_secret *secret,
                                   int remember, const char *published_fingerprint) {
    return client_start(workspace_key, host, port, "", result ? result->source_id : NULL, NULL, device, 0, result,
                        store_path, secret, remember, published_fingerprint, 1, NULL);
}
#endif

struct oca_net *oca_client_net(oca_client *c) { return c ? c->net : NULL; }

/* Keep talking mode fed (ARCH-111): with nothing in hand and nothing on its way,
 * ask for the next queued message's speech. One at a time, so the rendering the
 * listener is about to hear is the one the daemon is working on. */
static void listen_pump(oca_client *c) {
    oca_model *m = &c->model;
    if (!m->listen_channel || m->listen_fetching || m->listen_ready || m->listen_playing) return;
    if (m->n_listen_queue == 0) return;
    uint64_t id = m->listen_queue[0];
    memmove(m->listen_queue, m->listen_queue + 1, (m->n_listen_queue - 1) * sizeof *m->listen_queue);
    m->n_listen_queue--;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LISTEN_FETCH);
    if (!cmd) return;
    cmd->message_id = id;
    m->listen_fetching = id;
    oca_queue_push(&c->cmds, cmd);
}

static int summary_send(oca_client *c);
static void unsaved_check(oca_client *c);

void oca_client_tick(oca_client *c) {
    if (!c) return;
    oca_ev *e;
    while ((e = oca_queue_try_pop(&c->events)) != NULL) {
        oca_model_apply(&c->model, e);
        oca_ev_free(e);
    }
    unsaved_check(c);
    if (c->model.reactlist_resend && c->model.authed) {
        c->model.reactlist_resend = 0;
        if (c->model.reactlist_open && c->model.authed)
            oca_client_list_reactions(c, c->model.reactlist_resend_channel, c->model.reactlist_message);
    }
    if (c->model.summary_resend && c->model.authed) {
        c->model.summary_resend = 0;
        if (c->model.summary_open && c->model.summary_loading) summary_send(c);
    }
    if (c->model.moved_fetch_channel) {
        oca_client_history_around(c, c->model.moved_fetch_channel, c->model.moved_fetch_message, 50);
        c->model.moved_fetch_channel = c->model.moved_fetch_message = 0;
    }
    if (c->model.moved_fetch_thread) {
        c->model.moved_fetch_thread = 0;
        if (c->model.thread_open)
            oca_client_open_thread(c, c->model.thread_channel, c->model.thread_parent);
    }
    listen_pump(c);
}

int oca_client_step(oca_client *c) {
    if (!c) return 0;
    int on = oca_net_step(c->net);
    oca_client_tick(c);
    return on;
}

void oca_client_listen(oca_client *c, uint64_t channel_id, int on) {
    if (!c) return;
    oca_model *m = &c->model;
    /* Starting, stopping and moving to another conversation all begin from
     * silence: whatever was fetched or queued belonged to the old one. */
    free(m->listen_ready);
    m->listen_ready = NULL;
    m->listen_ready_len = 0;
    m->listen_ready_id = 0;
    m->listen_fetching = 0;
    m->listen_playing = 0;
    m->n_listen_queue = 0;
    m->listen_skipped = 0;
    m->listen_channel = (on && channel_id) ? channel_id : 0;
}

uint32_t oca_client_stt_send(oca_client *c, uint8_t mode, uint64_t channel_id, uint64_t thread_root,
                            const int16_t *pcm, size_t samples) {
    static _Atomic uint32_t next_id;
    if (!c || !pcm || !samples) return 0;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_STT_SEGMENT);
    if (!cmd) return 0;
    cmd->blob = malloc(samples * 2);
    if (!cmd->blob) { oca_cmd_free(cmd); return 0; }
    for (size_t i = 0; i < samples; i++) {          /* little-endian on the wire */
        uint16_t v = (uint16_t)pcm[i];
        cmd->blob[2 * i] = (uint8_t)v;
        cmd->blob[2 * i + 1] = (uint8_t)(v >> 8);
    }
    cmd->blob_len = samples * 2;
    uint32_t id = atomic_fetch_add(&next_id, 1) + 1;
    cmd->xfer_tag = id;
    cmd->op = mode;
    cmd->channel_id = channel_id;
    cmd->message_id = thread_root;
    oca_queue_push(&c->cmds, cmd);
    return id;
}

void oca_client_name_say(oca_client *c, uint64_t user_id, const char *voice_id) {
    if (!c || !user_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_VOICE_PREVIEW);
    if (!cmd) return;
    cmd->message_id = user_id;                 /* the person whose name it is */
    cmd->body = strdup(voice_id ? voice_id : "");
    if (!cmd->body) { oca_cmd_free(cmd); return; }
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_voice_preview(oca_client *c, const char *voice_id) {
    if (!c || !voice_id || !*voice_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_VOICE_PREVIEW);
    if (!cmd) return;
    cmd->body = strdup(voice_id);
    if (!cmd->body) { oca_cmd_free(cmd); return; }
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_listen_done(oca_client *c) {
    if (!c) return;
    c->model.listen_playing = 0;
    listen_pump(c);
}

const oca_model *oca_client_model(oca_client *c) {
    return c ? &c->model : NULL;
}

size_t oca_client_thread_notify_take(oca_client *c, int quiet, int paused,
                                    oca_thread_notice *out, size_t max) {
    if (!c) return 0;
    return oca_model_thread_notify_take(&c->model, quiet, paused, out, max);
}

static void send_as(oca_client *c, uint64_t channel_id, const char *body, uint8_t pin) {
    if (!c || !body) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SEND);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->body = strdup(body);
    cmd->pin = pin;
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_send(oca_client *c, uint64_t channel_id, const char *body) { send_as(c, channel_id, body, 0); }
void oca_client_send_pinned(oca_client *c, uint64_t channel_id, const char *body) { send_as(c, channel_id, body, 1); }

/* Forward a message into another conversation (REQ-057). `note` is the
 * forwarder's own words and may be empty; the attribution is NOT prose in the
 * body — the two source ids travel with the send and the daemon resolves the
 * rest, so the recipient's client renders a card it can recognise rather than
 * string-matching a sentence someone could equally have typed by hand. */
void oca_client_forward(oca_client *c, uint64_t to_channel, const char *note,
                       uint64_t src_channel, uint64_t src_message) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SEND);
    if (!cmd) return;
    cmd->channel_id = to_channel;
    cmd->body = strdup(note ? note : "");
    cmd->src_channel = src_channel;
    cmd->src_message = src_message;
    oca_queue_push(&c->cmds, cmd);
}

static void bookmark_cmd(oca_client *c, uint8_t op, uint64_t channel_id, uint64_t id, const char *title,
                         const char *address, uint16_t position, int as_tab) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_BOOKMARK);
    if (!cmd) return;
    cmd->op = op;
    cmd->channel_id = channel_id;
    cmd->message_id = id;
    cmd->bm_position = position;
    cmd->bm_as_tab = (uint8_t)(as_tab != 0);
    if (op == 1) {
        cmd->body = strndup(title ? title : "", OCW_MAX_BOOKMARK_TITLE + 1);
        cmd->body2 = strndup(address ? address : "", OCW_MAX_BOOKMARK_ADDRESS + 1);
        if (!cmd->body || !cmd->body2) { oca_cmd_free(cmd); return; }
    }
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_list_bookmarks(oca_client *c, uint64_t channel_id) { bookmark_cmd(c, 0, channel_id, 0, NULL, NULL, 0, 0); }
void oca_client_set_bookmark(oca_client *c, uint64_t channel_id, uint64_t id, const char *title, const char *address, int as_tab) {
    bookmark_cmd(c, 1, channel_id, id, title, address, 0, as_tab);
}
void oca_client_remove_bookmark(oca_client *c, uint64_t channel_id, uint64_t id) { bookmark_cmd(c, 2, channel_id, id, NULL, NULL, 0, 0); }
void oca_client_move_bookmark(oca_client *c, uint64_t channel_id, uint64_t id, uint16_t position) {
    bookmark_cmd(c, 3, channel_id, id, NULL, NULL, position, 0);
}

static void feed_cmd(oca_client *c, uint8_t op, uint64_t channel_id, uint64_t id, const char *url) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CHANNEL_FEED);
    if (!cmd) return;
    cmd->op = op;
    cmd->channel_id = channel_id;
    cmd->message_id = id;
    if (op == 1 && !(cmd->body = strndup(url ? url : "", OCW_FEED_URL_MAX + 1))) { oca_cmd_free(cmd); return; }
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_list_channel_feeds(oca_client *c, uint64_t channel_id) { feed_cmd(c, 0, channel_id, 0, NULL); }
void oca_client_add_channel_feed(oca_client *c, uint64_t channel_id, const char *url) { feed_cmd(c, 1, channel_id, 0, url); }
void oca_client_remove_channel_feed(oca_client *c, uint64_t channel_id, uint64_t feed_id) { feed_cmd(c, 2, channel_id, feed_id, NULL); }

void oca_client_backfill(oca_client *c, uint64_t channel_id) {
    if (!c) return;
    /* Ask at most once per channel; a known channel gets its flag set, an
     * unknown one is requested anyway (the reducer will create it on reply). */
    oca_channel *ch = oca_model_channel(&c->model, channel_id);
    if (ch) {
        if (ch->history_requested) return;
        ch->history_requested = 1;
        /* ...and a channel's bookmarks with it, once; changes come by themselves. */
        if (ch->kind == OCW_CHANNEL_KIND && ch->joined && !ch->e2e) oca_client_list_bookmarks(c, channel_id);
    }
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_BACKFILL);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_mark_read(oca_client *c, uint64_t channel_id) {
    if (!c) return;
    oca_channel *ch = oca_model_channel(&c->model, channel_id);
    uint64_t before = ch ? ch->read_marker : 0;
    oca_model_mark_read(&c->model, channel_id);
    ch = oca_model_channel(&c->model, channel_id);
    if (ch && ch->read_marker > before) {   /* advanced: ack the server (drives seen-by, REQ-090) */
        oca_cmd *cmd = oca_cmd_new(OCA_CMD_MARK_READ);
        if (cmd) { cmd->channel_id = channel_id; cmd->message_id = ch->read_marker; oca_queue_push(&c->cmds, cmd); }
    }
}

void oca_client_get_channel_description(oca_client *c, uint64_t channel_id) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_GET_CHANNEL_DESCRIPTION);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_get_channel_info(oca_client *c, uint64_t channel_id) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_GET_CHANNEL_INFO);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_mark_all_read(oca_client *c) {
    if (!c) return;
    /* Locally first, so the sidebar clears on the click rather than on the
     * reply -- the same order oca_client_mark_read uses. The daemon's own sweep
     * may reach further (a message that landed in between); the next cursor it
     * sends back settles it. */
    for (size_t i = 0; i < c->model.n_channels; i++)
        oca_model_mark_read(&c->model, c->model.channels[i].channel_id);
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_MARK_ALL_READ);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_react(oca_client *c, uint64_t channel_id, uint64_t message_id,
                     const char *emoji, uint8_t op) {
    if (!c || !emoji || !emoji[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_REACT);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    cmd->op = op;
    cmd->body = strdup(emoji);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_edit(oca_client *c, uint64_t channel_id, uint64_t message_id, const char *body) {
    if (!c || !body || !body[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_EDIT);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    cmd->body = strdup(body);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_delete(oca_client *c, uint64_t channel_id, uint64_t message_id) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_DELETE);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    oca_queue_push(&c->cmds, cmd);
}

/* ---- encrypted DMs (PRIVATE-DM.md) ------------------------------------------- */

static void pdm_cmd(oca_client *c, int type, uint64_t id) {
    if (!c || !id) return;
    oca_cmd *cmd = oca_cmd_new(type);
    if (!cmd) return;
    cmd->channel_id = id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_pdm_accept(oca_client *c, uint64_t pdm_id)       { pdm_cmd(c, OCA_CMD_PDM_ACCEPT, pdm_id); }
void oca_client_pdm_decline(oca_client *c, uint64_t pdm_id)      { pdm_cmd(c, OCA_CMD_PDM_DECLINE, pdm_id); }
void oca_client_pdm_close(oca_client *c, uint64_t pdm_id)        { pdm_cmd(c, OCA_CMD_PDM_CLOSE, pdm_id); }
void oca_client_pdm_trust(oca_client *c, uint64_t pdm_id)        { pdm_cmd(c, OCA_CMD_PDM_TRUST, pdm_id); }

/* ---- calls (REQ-150, REQ-301-305) ------------------------------------------ */

static void call_cmd(oca_client *c, int type, uint64_t call_id, const uint64_t *uids, int n) {
    if (!c || !call_id) return;
    oca_cmd *cmd = oca_cmd_new(type);
    if (!cmd) return;
    cmd->call_id = call_id;
    if (n > (int)OCW_MAX_CALL_INVITES) n = (int)OCW_MAX_CALL_INVITES;
    for (int i = 0; uids && i < n; i++) cmd->uids[cmd->n_uids++] = uids[i];
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_call_start(oca_client *c, uint64_t from_channel, const char *subject,
                          const uint64_t *invite, int n) {
    oca_client_call_start_thread(c, from_channel, 0, subject, invite, n);
}

void oca_client_call_start_thread(oca_client *c, uint64_t from_channel, uint64_t root, const char *subject,
                                 const uint64_t *invite, int n) {
    if (!c || !subject) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CALL_START);
    if (!cmd) return;
    if (!(cmd->body = strdup(subject))) { oca_cmd_free(cmd); return; }
    cmd->channel_id = from_channel;
    cmd->message_id = root;      /* the call's message goes in this thread (REQ-304) */
    if (n > (int)OCW_MAX_CALL_INVITES) n = (int)OCW_MAX_CALL_INVITES;
    for (int i = 0; invite && i < n; i++) cmd->uids[cmd->n_uids++] = invite[i];
    c->model.call_pending = 1;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_call_join(oca_client *c, uint64_t call_id) {
    if (!c || !call_id) return;
    c->model.call_pending = 1;
    call_cmd(c, OCA_CMD_CALL_JOIN, call_id, NULL, 0);
}

void oca_client_call_record(oca_client *c, uint64_t call_id, int on) {
    if (!c || !call_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CALL_RECORD);
    if (!cmd) return;
    cmd->call_id = call_id;
    cmd->op = (uint8_t)(on ? 1 : 0);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_call_history(oca_client *c, uint64_t before_ms) {
    oca_cmd *cmd = c ? oca_cmd_new(OCA_CMD_CALL_HISTORY) : NULL;
    if (!cmd) return;
    cmd->start_ms = before_ms;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_calls_seen(oca_client *c, uint64_t seen_ms) {
    if (c) oca_model_calls_seen(&c->model, seen_ms);
}

void oca_client_call_detail(oca_client *c, uint64_t call_id, uint32_t line_from) {
    oca_cmd *cmd = c && call_id ? oca_cmd_new(OCA_CMD_CALL_DETAIL) : NULL;
    if (!cmd) return;
    cmd->call_id = call_id;
    cmd->req_id = line_from;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_call_leave(oca_client *c, uint64_t call_id) {
    if (!c) return;
    /* Leaving while getting back in is over here at once, connected or not:
     * the command waits for a connection, the window does not. */
    if (c->model.call_rejoining && c->model.call_rejoining == call_id) {
        c->model.call_rejoining = 0;
        memset(&c->model.call, 0, sizeof c->model.call);
    }
    call_cmd(c, OCA_CMD_CALL_LEAVE, call_id, NULL, 0);
}
void oca_client_call_decline(oca_client *c, uint64_t call_id) { call_cmd(c, OCA_CMD_CALL_DECLINE, call_id, NULL, 0); }
void oca_client_call_end(oca_client *c, uint64_t call_id)     { call_cmd(c, OCA_CMD_CALL_END, call_id, NULL, 0); }

void oca_client_call_share(oca_client *c, uint64_t call_id, int on) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CALL_SHARE);
    if (!cmd) return;
    cmd->call_id = call_id;
    cmd->op = (uint8_t)(on ? 1 : 0);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_call_transcribe(oca_client *c, uint64_t call_id, uint8_t action) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CALL_TRANSCRIBE);
    if (!cmd) return;
    cmd->call_id = call_id;
    cmd->op = action;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_call_camera(oca_client *c, uint64_t call_id, int on) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CALL_CAMERA);
    if (!cmd) return;
    cmd->call_id = call_id;
    cmd->op = (uint8_t)(on ? 1 : 0);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_call_video_sub(oca_client *c, uint64_t call_id, int all, const uint64_t *users, int n) {
    if (!c || n < 0) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CALL_VIDEO_SUB);
    if (!cmd) return;
    cmd->call_id = call_id;
    cmd->op = (uint8_t)(all ? 1 : 0);
    if (n > (int)OCW_MAX_CALL_INVITES) n = (int)OCW_MAX_CALL_INVITES;
    for (int i = 0; !all && users && i < n; i++) cmd->uids[cmd->n_uids++] = users[i];
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_call_watch_share(oca_client *c, uint64_t call_id, uint64_t sharer) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CALL_SHARE_WATCH);
    if (!cmd) return;
    cmd->call_id = call_id;
    if (sharer) cmd->uids[cmd->n_uids++] = sharer;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_call_invite(oca_client *c, uint64_t call_id, const uint64_t *uids, int n) {
    if (n > 0) call_cmd(c, OCA_CMD_CALL_INVITE, call_id, uids, n);
}

void oca_client_set_call_media(oca_client *c, const occ_call_media *media, void *ctx) {
    if (c) oca_net_set_call_media(c->net, media, ctx);
}

size_t oca_client_call_notify_take(oca_client *c, int quiet, int paused,
                                  oca_call_notice *out, size_t max) {
    return c ? oca_model_call_notify_take(&c->model, quiet, paused, out, max) : 0;
}

void oca_client_typing(oca_client *c, uint64_t channel_id, uint64_t thread_root) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_TYPING);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = thread_root;   /* the thread the composer is in, 0 the main scroll */
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_open_thread(oca_client *c, uint64_t channel_id, uint64_t parent_id) {
    if (!c) return;
    oca_model_open_thread(&c->model, channel_id, parent_id);   /* frontend view state */
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_OPEN_THREAD);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = parent_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_reply(oca_client *c, uint64_t channel_id, uint64_t parent_id, const char *body,
                     int also_channel) {
    if (!c || !body || !body[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_REPLY);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = parent_id;
    cmd->also_channel = also_channel ? 1 : 0;
    cmd->body = strdup(body);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_close_thread(oca_client *c) {
    if (!c) return;
    oca_model_close_thread(&c->model);
}

void oca_client_search(oca_client *c, const char *query, uint8_t sort) {
    oca_client_search_in(c, query, sort, 0);
}

void oca_client_search_in(oca_client *c, const char *query, uint8_t sort, uint64_t channel_id) {
    if (!c || !query || !query[0]) return;
    oca_model_search_begin_scoped(&c->model, query, channel_id);   /* clears prior hits + records it */
    c->model.search_sort = sort;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SEARCH);
    if (!cmd) return;
    cmd->body = strdup(query);
    cmd->op = sort;
    cmd->channel_id = c->model.search_scope;      /* 0 when a typed in: won */
    oca_queue_push(&c->cmds, cmd);
}

/* the next page of the CURRENT search, in its order. The cursor is the last hit
 * shown -- its id, and by relevance its rank -- a keyset, so a message posted
 * while you page cannot make a row repeat or vanish the way an OFFSET would. The
 * query and the order are re-sent verbatim because the server holds no search
 * state; that is deliberate (a stateless server cannot leak a stale cursor).
 *
 * Appends rather than replacing: oca_model_search_begin is NOT called here. */
void oca_client_search_more(oca_client *c) {
    if (!c || !c->model.search_query[0] || !c->model.n_search) return;
    const oca_search_result *last = &c->model.search_results[c->model.n_search - 1];
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SEARCH);
    if (!cmd) return;
    cmd->body = strdup(c->model.search_query);
    cmd->op = c->model.search_sort;
    cmd->message_id = last->message_id;
    cmd->rank = last->rank;
    cmd->channel_id = c->model.search_scope;      /* the same conversation, page after page */
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_close_search(oca_client *c) {
    if (!c) return;
    oca_model_close_search(&c->model);
}

static void dmconv_cmd(oca_client *c, uint64_t channel_id, uint8_t op, const char *name) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_DMCONV);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->op = op;
    if (name) { cmd->body = strndup(name, OCW_MAX_CHANNEL_NAME); if (!cmd->body) { oca_cmd_free(cmd); return; } }
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_dmconv_propose(oca_client *c, uint64_t channel_id, const char *name) { dmconv_cmd(c, channel_id, 0, name ? name : ""); }
void oca_client_dmconv_answer(oca_client *c, uint64_t channel_id, int agree) { dmconv_cmd(c, channel_id, agree ? 1 : 2, NULL); }
void oca_client_dmconv_withdraw(oca_client *c, uint64_t channel_id) { dmconv_cmd(c, channel_id, 3, NULL); }

void oca_client_create_channel_ex(oca_client *c, const char *name, int is_public) {
    oca_client_create_channel_with(c, name, is_public, NULL, NULL);
}

void oca_client_create_channel_with(oca_client *c, const char *name, int is_public,
                                    const char *topic, const char *description) {
    if (!c || !name || !name[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CREATE_CHANNEL);
    if (!cmd) return;
    cmd->body = strdup(name);
    cmd->body2 = strdup(topic ? topic : "");
    cmd->body3 = strdup(description ? description : "");
    if (!cmd->body || !cmd->body2 || !cmd->body3) { oca_cmd_free(cmd); return; }
    cmd->op = (uint8_t)(is_public ? 1 : 0);
    oca_queue_push(&c->cmds, cmd);
}

/* CREATE_CHANNEL has always carried is_public on the wire; this facade dropped
 * it and hardcoded public. Kept as the public-channel shorthand. */
void oca_client_create_search_channel(oca_client *c, const char *name, const char *query, uint8_t scope) {
    if (!c || !query || !query[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CREATE_SEARCH_CHANNEL);
    if (!cmd) return;
    cmd->body = strdup(name ? name : "");
    cmd->body2 = strdup(query);
    cmd->op = scope;
    if (!cmd->body || !cmd->body2) { oca_cmd_free(cmd); return; }
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_search_query(oca_client *c, uint64_t channel_id, const char *query) {
    if (!c || !query || !query[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_SEARCH_QUERY);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->body = strdup(query);
    if (!cmd->body) { oca_cmd_free(cmd); return; }
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_create_channel(oca_client *c, const char *name) {
    oca_client_create_channel_ex(c, name, 1);
}

void oca_client_history(oca_client *c, uint64_t channel_id, uint64_t before_message_id) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_HISTORY);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = before_message_id;
    oca_queue_push(&c->cmds, cmd);
}

static void chan_member_op(oca_client *c, int type, uint64_t channel_id, uint64_t user_id) {
    if (!c || !channel_id || !user_id) return;
    oca_cmd *cmd = oca_cmd_new(type);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = user_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_channel_invite(oca_client *c, uint64_t channel_id, uint64_t user_id) {
    chan_member_op(c, OCA_CMD_CHANNEL_INVITE, channel_id, user_id);
}

void oca_client_channel_kick(oca_client *c, uint64_t channel_id, uint64_t user_id) {
    chan_member_op(c, OCA_CMD_CHANNEL_KICK, channel_id, user_id);
}

static void channel_op(oca_client *c, int type, uint64_t channel_id) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(type);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_join_channel(oca_client *c, uint64_t channel_id)  { channel_op(c, OCA_CMD_JOIN_CHANNEL, channel_id); }
void oca_client_leave_channel(oca_client *c, uint64_t channel_id) { channel_op(c, OCA_CMD_LEAVE_CHANNEL, channel_id); }

void oca_client_channel_visited(oca_client *c, uint64_t channel_id, uint64_t now_ms) {
    if (!c) return;
    oca_channel *ch = oca_model_channel(&c->model, channel_id);
    if (!ch || !ch->joined || ch->kind != OCW_CHANNEL_KIND) return;
    /* The daemon keeps one an hour; asking more often would only be dropped. */
    if (ch->last_visit && now_ms >= ch->last_visit && now_ms - ch->last_visit < 3600ull * 1000) return;
    ch->last_visit = now_ms;
    channel_op(c, OCA_CMD_CHANNEL_VISITED, channel_id);
}

void oca_client_message_versions(oca_client *c, uint64_t channel_id, uint64_t message_id) {
    if (!c || !channel_id || !message_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_MESSAGE_VERSIONS);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_channels(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_CHANNELS);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_users(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_USERS);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_presence(oca_client *c, uint8_t status) {
    if (!c) return;
    oca_model_note_presence(&c->model, c->model.user_id, status);   /* reflect locally */
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_PRESENCE);
    if (!cmd) return;
    cmd->op = status;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_toggle_roster(oca_client *c, int open) {
    if (!c) return;
    c->model.roster_open = open ? 1 : 0;
    if (open) oca_client_list_users(c);   /* refresh on open */
}

void oca_client_open_dm(oca_client *c, uint64_t user_id, int e2e) {
    if (!c || !user_id) return;
    oca_cmd *cmd = oca_cmd_new(e2e ? OCA_CMD_PDM_OPEN : OCA_CMD_OPEN_DM);
    if (!cmd) return;
    cmd->channel_id = user_id;   /* reused as the target user id */
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_alt_text(oca_client *c, uint64_t attachment_id, const char *alt) {
    if (!c || !attachment_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_ALT_TEXT);
    if (!cmd) return;
    cmd->message_id = attachment_id;
    cmd->body = strndup(alt ? alt : "", OCW_ALT_TEXT_MAX);
    if (!cmd->body) { oca_cmd_free(cmd); return; }
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_pin(oca_client *c, uint64_t channel_id, uint64_t message_id, uint8_t op) {
    if (!c || !message_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_PIN);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    cmd->op = op;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_pins(oca_client *c, uint64_t channel_id) {
    if (!c || !channel_id) return;
    oca_model_pinlist_begin(&c->model, channel_id);   /* clears prior + marks loading */
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_PINS);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_update_channel(oca_client *c, uint64_t channel_id, uint8_t op, const char *value) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_UPDATE_CHANNEL);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->op = op;
    cmd->body = strdup(value ? value : "");
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_history_around(oca_client *c, uint64_t channel_id, uint64_t message_id, uint16_t limit) {
    if (!c || !channel_id || !message_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_HISTORY_AROUND);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    cmd->op = (uint8_t)(limit > 255 ? 255 : limit);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_find_at_time(oca_client *c, uint64_t channel_id, uint64_t parent_id, uint64_t at_ms) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_FIND_AT_TIME);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = parent_id;
    cmd->server_time = at_ms;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_save_item(oca_client *c, uint64_t message_id, uint8_t op) {
    if (!c || !message_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SAVE_ITEM);
    if (!cmd) return;
    cmd->message_id = message_id; cmd->op = op;
    /* The frame is the item's whole state: a save again keeps its reminder. */
    cmd->server_time = op ? oca_model_reminder(&c->model, message_id) : 0;
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_set_reminder(oca_client *c, uint64_t message_id, uint64_t at_ms) {
    if (!c || !message_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SAVE_ITEM);
    if (!cmd) return;
    cmd->message_id = message_id; cmd->op = OCW_SAVE_ADD;
    cmd->server_time = at_ms;
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_set_collapsed(oca_client *c, uint64_t message_id, int on) {
    if (!c || !message_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_COLLAPSED);
    if (!cmd) return;
    cmd->message_id = message_id; cmd->op = on ? 1 : 0;
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_move_message(oca_client *c, uint64_t message_id, uint64_t dest_channel,
                            uint64_t dest_parent, int leave_marker) {
    if (!c || !message_id || !dest_channel) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_MOVE_MESSAGE);
    if (!cmd) return;
    cmd->message_id = message_id; cmd->channel_id = dest_channel;
    cmd->parent_id = dest_parent; cmd->op = leave_marker ? 1 : 0;
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_saved_done(oca_client *c, uint64_t message_id, int done) {
    oca_client_save_item(c, message_id, done ? OCW_SAVE_DONE : OCW_SAVE_UNDONE);
}

void oca_client_set_todo(oca_client *c, uint8_t op, uint64_t id, const char *text, uint64_t due_ms, uint64_t remind_ms) {
    if (!c || (op != OCW_TODO_ADD && !id)) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_TODO);
    if (!cmd) return;
    cmd->op = op; cmd->message_id = id; cmd->server_time = due_ms; cmd->remind_at = remind_ms;
    if (text) { cmd->body = strndup(text, OCW_TODO_TEXT_MAX); if (!cmd->body) { oca_cmd_free(cmd); return; } }
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_saved(oca_client *c) {
    if (!c) return;
    oca_model_saved_begin(&c->model);
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_SAVED);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}
void oca_client_list_activity(oca_client *c, uint8_t filter) {
    if (!c) return;
    /* Open the list BEFORE asking, as every other list command does: the fold
     * drops an entry that arrives while the list is closed, so without this the
     * feed was silently empty however many rows the server sent. */
    oca_model_activity_begin(&c->model);
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_ACTIVITY);
    if (!cmd) return;
    cmd->op = filter;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_members(oca_client *c, uint64_t channel_id) {
    if (!c || !channel_id) return;
    oca_model_chanmem_begin(&c->model, channel_id);
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_MEMBERS);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_files(oca_client *c, uint64_t channel_id) { oca_client_list_files_from(c, channel_id, 0); }

void oca_client_list_files_from(oca_client *c, uint64_t channel_id, uint64_t uploader_id) {
    if (!c) return;
    oca_model_filelist_begin(&c->model, channel_id);
    c->model.filelist_uploader = uploader_id;   /* Load more keeps asking for theirs */
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_FILES);
    if (!cmd) return;
    cmd->channel_id = channel_id;      /* 0 = every channel I can read */
    cmd->files_uploader = uploader_id; /* 0 = anyone's */
    oca_model_files_asked(&c->model, 0, channel_id);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_search_files(oca_client *c, const char *query) {
    if (!c) return;
    oca_model *m = &c->model;
    m->n_sfiles = 0;
    m->sfiles_more = 0;
    snprintf(m->sfiles_query, sizeof m->sfiles_query, "%s", query ? query : "");
    m->sfiles_loading = m->sfiles_query[0] != 0;
    if (!m->sfiles_query[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_FILES);
    if (!cmd) { m->sfiles_loading = 0; return; }
    cmd->channel_id = 0;
    cmd->body = strdup(m->sfiles_query);
    oca_model_files_asked(m, 1, 0);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_search_files_more(oca_client *c) {
    if (!c) return;
    oca_model *m = &c->model;
    if (m->sfiles_loading || !m->sfiles_more || !m->n_sfiles || !m->sfiles_query[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_FILES);
    if (!cmd) return;
    cmd->channel_id = 0;
    cmd->server_time = m->sfiles[m->n_sfiles - 1].created_at;
    cmd->message_id = m->sfiles[m->n_sfiles - 1].id;
    cmd->body = strdup(m->sfiles_query);
    m->sfiles_loading = 1;
    oca_model_files_asked(m, 1, 0);
    oca_queue_push(&c->cmds, cmd);
}

/* The next page of the open files list (REQ-143). The cursor is the last row the
 * model holds -- its created-at and id -- so a file uploaded meanwhile cannot
 * make a row repeat or vanish, and the entries that arrive are APPENDED to the
 * ones already listed rather than replacing them. Nothing happens when the
 * daemon said there are no more, or while a page is already on its way. */
void oca_client_list_files_more(oca_client *c) {
    if (!c) return;
    oca_model *m = &c->model;
    if (!m->filelist_open || m->filelist_loading || !m->files_more || m->n_files == 0) return;
    const oca_file_view *last = &m->files[m->n_files - 1];
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_FILES);
    if (!cmd) return;
    cmd->channel_id = m->filelist_channel;
    cmd->folder_id = m->filelist_folder;
    cmd->files_uploader = m->filelist_uploader;
    cmd->server_time = last->created_at;
    cmd->message_id = last->id;
    m->filelist_loading = 1;           /* the entries append; the list stays */
    oca_model_files_asked(m, 0, m->filelist_channel);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_folder_files(oca_client *c, uint64_t folder_id) {
    if (!c || !folder_id) return;
    oca_model_filelist_begin(&c->model, 0);
    c->model.filelist_folder = folder_id;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_FILES);
    if (!cmd) return;
    cmd->folder_id = folder_id;
    oca_queue_push(&c->cmds, cmd);
}

static void folder_cmd(oca_client *c, int type, uint8_t op, uint64_t folder_id, const char *name,
                       uint16_t position, uint64_t attachment_id) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(type);
    if (!cmd) return;
    cmd->folder_op = op; cmd->folder_id = folder_id; cmd->folder_position = position;
    cmd->message_id = attachment_id;
    if (name) cmd->body = strdup(name);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_file_folder(oca_client *c, uint8_t op, uint64_t folder_id, const char *name, uint16_t position) {
    folder_cmd(c, OCA_CMD_SET_FILE_FOLDER, op, folder_id, name, position, 0);
}

void oca_client_sidebar_suggestions(oca_client *c) {
    oca_cmd *cmd = c ? oca_cmd_new(OCA_CMD_SIDEBAR_SUGGESTIONS) : NULL;
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_file_access(oca_client *c, uint64_t attachment_id) {
    if (!c || !attachment_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_FILE_ACCESS);
    if (!cmd) return;
    cmd->message_id = attachment_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_folder_item(oca_client *c, uint8_t op, uint64_t folder_id, uint64_t attachment_id) {
    if (folder_id && attachment_id) folder_cmd(c, OCA_CMD_FILE_FOLDER_ITEM, op, folder_id, NULL, 0, attachment_id);
}

void oca_client_file_star(oca_client *c, uint64_t attachment_id, int on) {
    if (attachment_id) folder_cmd(c, OCA_CMD_FILE_FOLDER_ITEM, on ? OCW_FOLDER_ITEM_STAR : OCW_FOLDER_ITEM_UNSTAR, 0, NULL, 0, attachment_id);
}

void oca_client_file_opened(oca_client *c, uint64_t attachment_id) {
    if (attachment_id) folder_cmd(c, OCA_CMD_FILE_FOLDER_ITEM, OCW_FOLDER_ITEM_OPENED, 0, NULL, 0, attachment_id);
}

void oca_client_close_files(oca_client *c) {
    if (c) oca_model_close_filelist(&c->model);
}

void oca_client_close_pins(oca_client *c) {
    if (c) oca_model_close_pinlist(&c->model);
}

/* The open summary's request, as asked: sent when it is asked for, and again
 * on a new connection while it is still waiting, since the daemon drops what a
 * closed connection was waiting for. */
static void summary_leave(oca_client *c, int type);

static int summary_send(oca_client *c) {
    oca_model *m = &c->model;
    if (m->summary_notice) {
        /* Opened from a notice: asked for that again. */
        oca_cmd *cmd = oca_cmd_new(OCA_CMD_SUMMARY_OPEN);
        if (!cmd) return -1;
        cmd->req_id = m->summary_req;
        cmd->message_id = m->summary_notice;
        oca_queue_push(&c->cmds, cmd);
        return 0;
    }
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SUMMARIZE);
    if (!cmd) return -1;
    cmd->channel_id = m->summary_channel;
    cmd->req_id = m->summary_req;
    cmd->scope = m->summary_scope;
    cmd->message_id = m->summary_scope == OCW_SUM_THREAD ? m->summary_root        /* the thread */
                    : m->summary_scope == OCW_SUM_FILE ? m->summary_attachment    /* the file */
                    : 0;
    cmd->start_ms = m->summary_scope == OCW_SUM_RANGE ? m->summary_start : 0;
    cmd->end_ms = m->summary_scope == OCW_SUM_RANGE ? m->summary_end : 0;
    oca_queue_push(&c->cmds, cmd);
    return 0;
}

uint32_t oca_client_summarize(oca_client *c, uint64_t channel_id, uint8_t scope, uint64_t start_ms, uint64_t end_ms) {
    if (!c || !channel_id || scope > OCW_SUM_TODAY) return 0;
    /* One still being made goes on unwatched: its person is told when it is. */
    summary_leave(c, OCA_CMD_SUMMARY_DETACH);
    if (++c->next_req == 0) c->next_req = 1;
    uint32_t req = c->next_req;
    if (scope != OCW_SUM_RANGE) start_ms = end_ms = 0;
    oca_model_summary_begin(&c->model, channel_id, scope, start_ms, end_ms, req);
    if (summary_send(c) != 0) { oca_model_close_summary(&c->model); return 0; }
    return req;
}

uint32_t oca_client_summarize_file(oca_client *c, uint64_t channel_id, uint64_t attachment_id, const char *name) {
    if (!c || !channel_id || !attachment_id) return 0;
    summary_leave(c, OCA_CMD_SUMMARY_DETACH);
    if (++c->next_req == 0) c->next_req = 1;
    uint32_t req = c->next_req;
    oca_model_summary_begin(&c->model, channel_id, OCW_SUM_FILE, 0, 0, req);
    c->model.summary_attachment = attachment_id;
    snprintf(c->model.summary_file_name, sizeof c->model.summary_file_name, "%s", name ? name : "");
    if (summary_send(c) != 0) { oca_model_close_summary(&c->model); return 0; }
    return req;
}

uint32_t oca_client_summary_retry(oca_client *c) {
    if (!c) return 0;
    const oca_model *m = &c->model;
    if (!m->summary_open || m->summary_loading || m->summary_status == OCW_SUM_OK ||
        m->summary_status == OCW_SUM_FORBIDDEN)
        return 0;
    if (m->summary_scope == OCW_SUM_THREAD) return oca_client_summarize_thread(c, m->summary_channel, m->summary_root);
    if (m->summary_scope == OCW_SUM_FILE) {
        char name[256];
        snprintf(name, sizeof name, "%s", m->summary_file_name);
        return oca_client_summarize_file(c, m->summary_channel, m->summary_attachment, name);
    }
    return oca_client_summarize(c, m->summary_channel, m->summary_scope, m->summary_start, m->summary_end);
}

uint32_t oca_client_summarize_thread(oca_client *c, uint64_t channel_id, uint64_t root) {
    if (!c || !channel_id || !root) return 0;
    summary_leave(c, OCA_CMD_SUMMARY_DETACH);
    if (++c->next_req == 0) c->next_req = 1;
    uint32_t req = c->next_req;
    oca_model_summary_begin(&c->model, channel_id, OCW_SUM_THREAD, 0, 0, req);
    c->model.summary_root = root;
    if (summary_send(c) != 0) { oca_model_close_summary(&c->model); return 0; }
    return req;
}

/* The open summary's request, told to the daemon by `type` (DETACH or
 * CANCEL) while it is still being made, and the pane closed. */
static void summary_leave(oca_client *c, int type) {
    oca_model *m = &c->model;
    if (m->summary_open && m->summary_loading && !m->summary_notice && m->summary_req) {
        oca_cmd *cmd = oca_cmd_new(type);
        if (cmd) { cmd->req_id = m->summary_req; oca_queue_push(&c->cmds, cmd); }
    }
    oca_model_close_summary(m);
}

/* Closing a summary still being made stops watching it: it goes on, and the
 * daemon tells its person when it is made (SUMMARY_READY). */
void oca_client_close_summary(oca_client *c) {
    if (c) summary_leave(c, OCA_CMD_SUMMARY_DETACH);
}

void oca_client_summary_detach(oca_client *c) {
    if (c) summary_leave(c, OCA_CMD_SUMMARY_DETACH);
}

void oca_client_summary_cancel(oca_client *c) {
    if (c) summary_leave(c, OCA_CMD_SUMMARY_CANCEL);
}

uint32_t oca_client_summary_open_notice(oca_client *c, uint64_t notice_id, uint64_t channel_id, uint8_t scope) {
    if (!c || !notice_id) return 0;
    oca_model *m = &c->model;
    const oca_summary_notice *n = oca_model_summary_notice(m, notice_id);
    uint64_t ch = n ? n->channel_id : channel_id, start = n ? n->start_ms : 0, end = n ? n->end_ms : 0;
    uint8_t sc = n ? n->scope : scope;
    if (!ch) return 0;
    summary_leave(c, OCA_CMD_SUMMARY_DETACH);
    if (++c->next_req == 0) c->next_req = 1;
    uint32_t req = c->next_req;
    oca_model_summary_begin(m, ch, sc, start, end, req);
    m->summary_notice = notice_id;
    oca_model_summary_notice_drop(m, notice_id);
    if (summary_send(c) != 0) { oca_model_close_summary(m); return 0; }
    return req;
}

void oca_client_summary_dismiss(oca_client *c, uint64_t notice_id) {
    if (!c || !notice_id) return;
    oca_model_summary_notice_drop(&c->model, notice_id);
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SUMMARY_DISMISS);
    if (cmd) { cmd->message_id = notice_id; oca_queue_push(&c->cmds, cmd); }
}

void oca_client_list_reactions(oca_client *c, uint64_t channel_id, uint64_t message_id) {
    if (!c || !message_id) return;
    oca_model_reactlist_begin(&c->model, message_id);   /* clears prior + records it */
    c->model.reactlist_resend_channel = channel_id;     /* where to ask again after a reconnect */
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_REACTIONS);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_close_reactions(oca_client *c) {
    if (!c) return;
    oca_model_close_reactlist(&c->model);
}

int oca_client_post_poll(oca_client *c, uint64_t channel_id, uint64_t parent_id, const char *question,
                        const char *const *options, uint8_t n, uint8_t flags, uint64_t close_at_ms) {
    if (!c || !channel_id || !question || !question[0] || !options || n < 2 || n > OCW_POLL_MAX_OPTIONS) return -1;
    for (uint8_t i = 0; i < n; i++)
        if (!options[i] || !options[i][0] || strlen(options[i]) > OCW_POLL_OPTION_MAX) return -1;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_POST_POLL);
    if (!cmd) return -1;
    cmd->channel_id = channel_id;
    cmd->message_id = parent_id;
    cmd->body = strdup(question);
    if (!cmd->body) { oca_cmd_free(cmd); return -1; }
    for (uint8_t i = 0; i < n; i++) snprintf(cmd->poll_opts[i], sizeof cmd->poll_opts[i], "%s", options[i]);
    cmd->n_poll_opts = n;
    cmd->poll_flags = flags & (OCW_POLL_MULTI | OCW_POLL_ANONYMOUS);
    cmd->poll_close_at_ms = close_at_ms;
    oca_queue_push(&c->cmds, cmd);
    return 0;
}

int oca_client_edit_poll(oca_client *c, uint64_t channel_id, uint64_t message_id,
                        const char *const *options, uint8_t n, uint8_t flags, uint64_t close_at_ms) {
    if (!c || !channel_id || !message_id || !options || n < 2 || n > OCW_POLL_MAX_OPTIONS) return -1;
    for (uint8_t i = 0; i < n; i++)
        if (!options[i] || !options[i][0] || strlen(options[i]) > OCW_POLL_OPTION_MAX) return -1;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_EDIT_POLL);
    if (!cmd) return -1;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    for (uint8_t i = 0; i < n; i++) snprintf(cmd->poll_opts[i], sizeof cmd->poll_opts[i], "%s", options[i]);
    cmd->n_poll_opts = n;
    cmd->poll_flags = flags & (OCW_POLL_MULTI | OCW_POLL_ANONYMOUS);
    cmd->poll_close_at_ms = close_at_ms;
    oca_queue_push(&c->cmds, cmd);
    return 0;
}

void oca_client_vote(oca_client *c, uint64_t channel_id, uint64_t message_id, const uint8_t *picks, uint8_t n) {
    if (!c || !message_id || n > OCW_POLL_MAX_OPTIONS || (n && !picks)) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_VOTE);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    if (n) memcpy(cmd->poll_picks, picks, n);
    cmd->n_poll_picks = n;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_todo_add(oca_client *c, uint64_t channel_id, uint64_t message_id,
                        const char *name, const char *description) {
    if (!c || !message_id || !name) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_TODO_ADD);
    if (!cmd) return;
    cmd->channel_id = channel_id; cmd->message_id = message_id;
    cmd->body = strdup(name);
    cmd->body2 = strdup(description ? description : "");
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_todo_mark(oca_client *c, uint64_t channel_id, uint64_t message_id, uint16_t task, int done) {
    if (!c || !message_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_TODO_MARK);
    if (!cmd) return;
    cmd->channel_id = channel_id; cmd->message_id = message_id;
    cmd->uses = task; cmd->op = done ? 1 : 0;
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_todo_rename(oca_client *c, uint64_t channel_id, uint64_t message_id, const char *title) {
    if (!c || !message_id || !title) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_TODO_RENAME);
    if (!cmd) return;
    cmd->channel_id = channel_id; cmd->message_id = message_id;
    cmd->body = strdup(title);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_poll_voters(oca_client *c, uint64_t channel_id, uint64_t message_id) {
    if (!c || !message_id) return;
    oca_model_voterlist_begin(&c->model, message_id);
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_POLL_VOTERS);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_close_poll_voters(oca_client *c) {
    if (!c) return;
    oca_model_close_voterlist(&c->model);
}

void oca_client_set_notify_pref(oca_client *c, uint64_t channel_id, uint8_t level) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_NOTIFY_PREF);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->op = level;
    oca_queue_push(&c->cmds, cmd);
}

/* The recurring schedule (REQ-136). `start_min`/`end_min` are the hours
 * notifications are ALLOWED; `days` applies only to OCW_DND_CUSTOM. The timezone
 * offset rides along because only this side knows it — the daemon would have to
 * carry tzdata into the thread that answers every push (ARCH-103). */
void oca_client_mail_address(oca_client *c, uint8_t op, uint64_t channel_id, uint8_t policy, const char *allow) {
    oca_cmd *cmd = c ? oca_cmd_new(OCA_CMD_MAIL_ADDRESS) : NULL;
    if (!cmd) return;
    cmd->op = op; cmd->channel_id = channel_id; cmd->mail_policy = policy;
    if (allow && allow[0]) cmd->body = strdup(allow);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_open_email(oca_client *c, const char *address) {
    oca_cmd *cmd = c && address && address[0] ? oca_cmd_new(OCA_CMD_OPEN_EMAIL) : NULL;
    if (!cmd) return;
    cmd->body = strdup(address);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_email_prefs(oca_client *c, const ocw_email_prefs *p) {
    oca_cmd *cmd = c && p ? oca_cmd_new(OCA_CMD_SET_EMAIL_PREFS) : NULL;
    if (!cmd) return;
    cmd->email = *p;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_recap_set(oca_client *c, uint16_t time_min, uint8_t days, const uint64_t *channels, uint8_t n) {
    if (!c || n > OCW_RECAP_MAX || time_min > 1439) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_RECAP_SET);
    if (!cmd) return;
    cmd->recap_time = time_min;
    cmd->recap_days = (uint8_t)(days & 0x7F);
    cmd->tz_offset_min = (int16_t)ocs_utc_offset_min();
    for (uint8_t i = 0; i < n && channels; i++) cmd->recap_ch[i] = channels[i];
    cmd->recap_n = channels ? n : 0;
    oca_queue_push(&c->cmds, cmd);
}

int oca_client_recap_toggle(oca_client *c, uint64_t channel_id) {
    if (!c || !channel_id) return -1;
    const oca_model *m = &c->model;
    uint64_t ch[OCW_RECAP_MAX];
    uint8_t n = 0;
    int had = 0;
    for (uint8_t i = 0; i < m->recap_n; i++) {
        if (m->recap_ch[i] == channel_id) { had = 1; continue; }
        ch[n++] = m->recap_ch[i];
    }
    if (!had) { if (n >= OCW_RECAP_MAX) return -1; ch[n++] = channel_id; }
    oca_client_recap_set(c, m->recap_time, m->recap_days, ch, n);
    return !had;
}

void oca_client_set_schedule(oca_client *c, uint8_t mode, int16_t tz_offset_min,
                            uint16_t start_min, uint16_t end_min,
                            const ocw_schedule_day *days, uint8_t n_days) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_SCHEDULE);
    if (!cmd) return;
    cmd->sched_mode = mode;
    cmd->tz_offset_min = tz_offset_min;
    cmd->sched_start_min = start_min;
    cmd->sched_end_min = end_min;
    if (n_days > OCW_SCHEDULE_DAYS) n_days = OCW_SCHEDULE_DAYS;
    for (uint8_t i = 0; i < n_days && days; i++) cmd->sched_days[i] = days[i];
    cmd->n_sched_days = days ? n_days : 0;
    oca_queue_push(&c->cmds, cmd);
}

/* Both lists are REPLACEMENTS (REQ-135): short, edited whole, and their terms
 * are their own identity, so there is nothing an add/remove pair could name. */
void oca_client_set_keywords(oca_client *c, const char terms[][OCW_KEYWORD_MAX], uint8_t n) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_KEYWORDS);
    if (!cmd) return;
    if (n > OCW_MAX_KEYWORDS) n = OCW_MAX_KEYWORDS;
    for (uint8_t i = 0; i < n && terms; i++)
        snprintf(cmd->kw_terms[i], OCW_KEYWORD_MAX, "%s", terms[i]);
    cmd->n_kw_terms = terms ? n : 0;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_user_mute(oca_client *c, uint64_t user_id, int on) {
    if (!c || !user_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_USER_MUTE);
    if (!cmd) return;
    cmd->mute_user_id = user_id;
    cmd->op = (uint8_t)(on ? 1 : 0);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_search_exclude(oca_client *c, uint64_t channel_id, int on) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_SEARCH_EXCLUDE);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->op = (uint8_t)(on ? 1 : 0);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_block(oca_client *c, uint64_t user_id, int on) {
    if (!c || !user_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_BLOCK);
    if (!cmd) return;
    cmd->block_user_id = user_id;
    cmd->op = (uint8_t)(on ? 1 : 0);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_dm_privacy(oca_client *c, int nobody) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_DM_PRIVACY);
    if (!cmd) return;
    cmd->op = (uint8_t)(nobody ? OCW_DM_PRIVACY_NOBODY : OCW_DM_PRIVACY_ANYONE);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_blocks(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_BLOCKS);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_priority(oca_client *c, const uint64_t *people, uint8_t n) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_PRIORITY);
    if (!cmd) return;
    if (n > OCW_MAX_PRIORITY) n = OCW_MAX_PRIORITY;
    for (uint8_t i = 0; i < n && people; i++) cmd->pri_people[i] = people[i];
    cmd->n_pri_people = people ? n : 0;
    oca_queue_push(&c->cmds, cmd);
}

/* Pause notifications for `minutes` from now; 0 ends a pause early (REQ-278).
 * Minutes rather than an instant because that is what the presets ARE, and the
 * daemon resolving them once is what keeps a pause off everybody's clock. */
void oca_client_set_snooze(oca_client *c, uint32_t minutes) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_SNOOZE);
    if (!cmd) return;
    cmd->message_id = minutes;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_read_receipts(oca_client *c, int share) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_READ_RECEIPTS);
    if (!cmd) return;
    cmd->message_id = share ? 1 : 0;
    oca_queue_push(&c->cmds, cmd);
}

/* Threads I am in, across channels (REQ-062). `filter` is OCW_THREADF_*. Opens
 * the list first, as every other list command does — the fold drops entries that
 * arrive while it is closed, which is the bug that made the activity feed look
 * permanently empty. */
void oca_client_list_threads(oca_client *c, uint8_t filter) {
    if (!c) return;
    oca_model_threads_begin(&c->model);
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_THREADS);
    if (!cmd) return;
    cmd->op = filter;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_thread_follow(oca_client *c, uint64_t channel_id, uint64_t root_id, uint8_t on) {
    if (!c || !root_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_THREAD_FOLLOW);
    if (!cmd) return;
    cmd->channel_id = channel_id; cmd->message_id = root_id; cmd->op = on;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_channel_thread_follow(oca_client *c, uint64_t channel_id, uint8_t on) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CHANNEL_THREAD_FOLLOW);
    if (!cmd) return;
    cmd->channel_id = channel_id; cmd->op = on ? 1 : 0;
    oca_queue_push(&c->cmds, cmd);
}

/* `up_to` 0 means every reply in it, which is what opening one means. */
void oca_client_mark_thread_read(oca_client *c, uint64_t root_id, uint64_t up_to) {
    if (!c || !root_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_MARK_THREAD_READ);
    if (!cmd) return;
    cmd->message_id = root_id; cmd->server_time = up_to;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_notify_prefs(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_NOTIFY_PREFS);
    if (cmd) oca_queue_push(&c->cmds, cmd);
    oca_client_mail_address(c, OCW_MAIL_SHOW, 0, 0, NULL);   /* and my own address for email */
}

void oca_client_toggle_prefs(oca_client *c, int open) {
    if (!c) return;
    oca_model_set_prefs_open(&c->model, open);
    if (open) oca_client_list_notify_prefs(c);   /* refresh on open */
}

void oca_client_set_client_type(oca_client *c, const char *client_type) {
    if (c) oca_net_set_client_type(c->net, client_type);
}

static void setting_send(oca_client *c, const char *key, const char *value) {
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_SETTING);
    if (!cmd) return;
    cmd->body  = strdup(key);
    cmd->body2 = strdup(value);                /* empty value deletes the key */
    oca_queue_push(&c->cmds, cmd);
}

static unsaved *unsaved_add(oca_client *c, const char *key) {
    if (c->n_un == c->cap_un) {
        size_t cap = c->cap_un ? c->cap_un * 2 : 8;
        unsaved *g = realloc(c->un, cap * sizeof *g);
        if (!g) return NULL;
        c->un = g; c->cap_un = cap;
    }
    unsaved *u = &c->un[c->n_un++];
    memset(u, 0, sizeof *u);
    snprintf(u->key, sizeof u->key, "%s", key);
    return u;
}

static unsaved *unsaved_find(oca_client *c, const char *key) {
    for (size_t i = 0; i < c->n_un; i++) if (!strcmp(c->un[i].key, key)) return &c->un[i];
    return NULL;
}

/* As text: a line each, the key, what it was and what it is, in hex. */
static void unsaved_keep(oca_client *c) {
    if (!c->un_keep) return;
    char *t = malloc(c->n_un * (2 * (OCW_SETTING_KEY_MAX + 2 * OCW_SETTING_VALUE_MAX) + 3) + 1), *w = t;
    if (!t) return;
    for (size_t i = 0; i < c->n_un; i++) {
        const char *part[3] = { c->un[i].key, c->un[i].was, c->un[i].value };
        for (int k = 0; k < 3; k++) {
            for (const char *p = part[k]; *p; p++) w += sprintf(w, "%02x", (unsigned char)*p);
            *w++ = k < 2 ? ' ' : '\n';
        }
    }
    *w = '\0';
    c->un_keep(c->un_name, t);
    free(t);
}

/* One of a line's parts into `out`, up to `end`: past it and `end`, or NULL when it is not one. */
static const char *unsaved_part(const char *p, char end, char *out, size_t cap) {
    size_t n = 0;
    for (unsigned b; *p != end; p += 2) {
        if (!isxdigit((unsigned char)p[0]) || !isxdigit((unsigned char)p[1]) || n + 1 >= cap || sscanf(p, "%2x", &b) != 1 || !b) return NULL;
        out[n++] = (char)b;
    }
    out[n] = '\0';
    return p + 1;
}

/* Each held against a snapshot just come whole: stored, it is done with; one from
 * the client before is sent, or is no longer wanted. */
static void unsaved_check(oca_client *c) {
    oca_model *m = &c->model;
    if (!m->settings_synced || m->settings_due || m->settings_gen == c->un_gen) return;
    c->un_gen = m->settings_gen;
    size_t k = 0, had = c->n_un;
    int moved = 0;
    for (size_t i = 0; i < had; i++) {
        unsaved u = c->un[i];
        const char *now = oca_model_setting(m, u.key);
        if (!now) now = "";
        if (!strcmp(now, u.value) || (u.due && strcmp(now, u.was) != 0)) continue;
        if (u.due) { u.due = 0; u.again = 1; setting_send(c, u.key, u.value); }
        /* Changed more than once: what is stored now is what the last changes it from. */
        if (strcmp(now, u.was) != 0) { snprintf(u.was, sizeof u.was, "%s", now); moved = 1; }
        if (u.again) oca_model_setting_put(m, u.key, u.value);
        c->un[k++] = u;
    }
    c->n_un = k;
    if (k != had || moved) unsaved_keep(c);
}

void oca_client_keep_unsaved(oca_client *c, const char *name, const char *kept,
                             void (*keep)(const char *name, const char *text)) {
    if (!c || !name || !keep || c->un_keep) return;
    c->un_name = strdup(name);
    if (!c->un_name) return;
    c->un_keep = keep;
    while (kept && *kept) {
        unsaved u;
        const char *p = unsaved_part(kept, ' ', u.key, sizeof u.key);
        if (p) p = unsaved_part(p, ' ', u.was, sizeof u.was);
        if (p) p = unsaved_part(p, '\n', u.value, sizeof u.value);
        if (!p) break;
        kept = p;
        unsaved *n = u.key[0] && !unsaved_find(c, u.key) ? unsaved_add(c, u.key) : NULL;   /* changed here since: that one */
        if (!n) continue;
        memcpy(n->was, u.was, sizeof n->was);
        memcpy(n->value, u.value, sizeof n->value);
        n->due = 1;
    }
    c->un_gen = 0;                             /* the settings may be here already */
    unsaved_check(c);
    unsaved_keep(c);
}

int oca_client_keeps_unsaved(const oca_client *c) { return c && c->un_keep; }

void oca_client_set_setting(oca_client *c, const char *key, const char *value) {
    if (!c || !key || !key[0]) return;
    if (!value) value = "";
    setting_send(c, key, value);
    const char *now = oca_model_setting(&c->model, key);
    if (!now) now = "";
    unsaved *u = unsaved_find(c, key);
    if (!u && !strcmp(now, value)) return;     /* as it is stored */
    if (!u && (u = unsaved_add(c, key)) != NULL) snprintf(u->was, sizeof u->was, "%s", now);
    if (!u) return;
    snprintf(u->value, sizeof u->value, "%s", value);
    u->due = 0;
    unsaved_keep(c);
}

void oca_client_save_sidebar(oca_client *c, const oca_sidebar_opts *o) {
    char enc[OCW_SETTING_VALUE_MAX + 1];
    if (!c || !o) return;
    /* The ids first, so one cut off part way still has the old value whole. A
     * section's own even when empty: the one before it there may have had some. */
    for (int k = 1; k < 2 + o->n_custom; k++) {
        oca_sidebar_ids_encode(o, k, enc, sizeof enc);
        oca_client_set_setting(c, oca_sidebar_key(k), enc);
    }
    oca_sidebar_opts_encode(o, enc, sizeof enc);
    oca_client_set_setting(c, oca_sidebar_key(0), enc);
}

void oca_client_set_draft(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                         const char *body) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_DRAFT);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = thread_root;
    cmd->body = strdup(body ? body : "");   /* empty deletes */
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_named_draft(oca_client *c, uint64_t channel_id, uint64_t draft_id,
                               const char *name, const char *body) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_DRAFT);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = 0;
    cmd->draft_id = draft_id;
    cmd->body  = strdup(body ? body : "");                       /* empty deletes */
    cmd->body3 = strdup(name && name[0] ? name : "Draft");
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_schedule(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                        uint64_t send_at_ms, const char *body) {
    if (!c || !channel_id || !body || !body[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SCHEDULE);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = thread_root;
    cmd->server_time = send_at_ms;
    cmd->body = strdup(body);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_scheduled(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_SCHEDULED);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_cancel_scheduled(oca_client *c, uint64_t id) {
    if (!c || !id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CANCEL_SCHEDULED);
    if (!cmd) return;
    cmd->message_id = id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_draft_to(oca_client *c, const char *recipients, const char *body) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_DRAFT);
    if (!cmd) return;
    cmd->channel_id = 0;                  /* not addressed yet */
    cmd->message_id = 0;
    cmd->body  = strdup(body ? body : "");
    cmd->body2 = strdup(recipients ? recipients : "");
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_drafts(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_DRAFTS);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_settings(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_SETTINGS);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_restore_message(oca_client *c, uint64_t channel_id, uint64_t message_id) {
    if (!c || !channel_id || !message_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_RESTORE);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_srvalerts_list(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SRVALERTS_LIST);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_srvalert_ack(oca_client *c, uint64_t id) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SRVALERT_ACK);
    if (!cmd) return;
    cmd->message_id = id;
    oca_queue_push(&c->cmds, cmd);
    oca_client_srvalerts_list(c);
}

void oca_client_storage_status(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_STORAGE_STATUS);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_usage(oca_client *c, unsigned days) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_USAGE);
    if (!cmd) return;
    cmd->usage_days = (uint16_t)(days < 1 ? 1 : days > OCW_USAGE_MAX_DAYS ? OCW_USAGE_MAX_DAYS : days);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_toggle_storage(oca_client *c, int open) {
    if (c) c->model.storage_open = open ? 1 : 0;
}

void oca_client_audit_query(oca_client *c, uint64_t before_ms) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_AUDIT_QUERY);
    if (!cmd) return;
    cmd->message_id = before_ms;
    /* The filter the model holds goes with every page. */
    cmd->op = c->model.audit_family;
    cmd->channel_id = c->model.audit_actor;
    if (c->model.audit_action[0]) cmd->body = strdup(c->model.audit_action);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_audit_filter(oca_client *c, uint8_t family, uint64_t actor_id, const char *action) {
    if (!c) return;
    c->model.audit_family = family;
    c->model.audit_actor = actor_id;
    snprintf(c->model.audit_action, sizeof c->model.audit_action, "%s", action ? action : "");
    oca_client_audit_query(c, 0);
}

void oca_client_toggle_audit(oca_client *c, int open) {
    if (c) c->model.audit_open = open ? 1 : 0;
}

void oca_client_set_display_name(oca_client *c, const char *name) {
    if (!c || !name || !name[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_DISPLAY_NAME);
    if (!cmd) return;
    cmd->body = strdup(name);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_email(oca_client *c, const char *email) {
    if (!c || !email) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_EMAIL);
    if (!cmd) return;
    cmd->body = strdup(email);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_role(oca_client *c, uint64_t user_id, uint8_t role) {
    if (!c || !user_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_ROLE);
    if (!cmd) return;
    cmd->channel_id = user_id;   /* reused as the target user id */
    cmd->op = role;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_invite_user(oca_client *c, uint8_t role) {
    oca_client_invite(c, role, NULL, 1);
}

void oca_client_invite(oca_client *c, uint8_t role, const char *email, uint16_t uses) {
    if (!c) return;
    /* An address is sent as typed, trimmed of the spaces a paste brings along;
     * the daemon lower-cases and checks it. */
    char addr[256] = "";
    if (email) {
        while (*email == ' ' || *email == '\t') email++;
        size_t n = strlen(email);
        while (n && (email[n - 1] == ' ' || email[n - 1] == '\t' ||
                     email[n - 1] == '\r' || email[n - 1] == '\n')) n--;
        if (n >= sizeof addr) return;   /* longer than any address */
        memcpy(addr, email, n);
        addr[n] = '\0';
    }
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_INVITE_USER);
    if (!cmd) return;
    cmd->op = role;
    cmd->uses = uses;
    if (addr[0]) {
        cmd->body = strdup(addr);
        if (!cmd->body) { oca_cmd_free(cmd); return; }
    }
    oca_model_invite_asked(&c->model, addr);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_remove_user(oca_client *c, uint64_t user_id) {
    if (!c || !user_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_REMOVE_USER);
    if (!cmd) return;
    cmd->channel_id = user_id;   /* reused as the target user id */
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_deactivate_self(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_DEACTIVATE_SELF);
    if (!cmd) return;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_reset_credential(oca_client *c, uint64_t user_id, int clear_step) {
    if (!c || !user_id) return;
    c->model.reset_token[0] = '\0';
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_RESET_CREDENTIAL);
    if (!cmd) return;
    cmd->channel_id = user_id;   /* reused as the target user id */
    cmd->op = clear_step ? 1 : 0;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_admin_bulk(oca_client *c, uint8_t op, uint8_t role, const uint64_t *ids, size_t n) {
    if (!c || !op || !ids || !n) return;
    oca_model *m = &c->model;
    memset(&m->bulk, 0, sizeof m->bulk);
    if (n > sizeof m->bulk.ids / sizeof m->bulk.ids[0]) n = sizeof m->bulk.ids / sizeof m->bulk.ids[0];
    m->bulk.op = op; m->bulk.role = role;
    memcpy(m->bulk.ids, ids, n * sizeof *ids);
    m->bulk.n = (uint16_t)n;
    m->bulk.running = 1;
    oca_client_admin_bulk_step(c);
}

void oca_client_admin_bulk_step(oca_client *c) {
    if (!c) return;
    oca_model *m = &c->model;
    if (!m->bulk.running || m->bulk.awaiting) return;
    if (m->bulk.next >= m->bulk.n) { m->bulk.running = 0; return; }
    uint64_t uid = m->bulk.ids[m->bulk.next++];
    m->bulk.awaiting = 1;
    m->bulk.awaiting_id = uid;
    if (m->bulk.op == OCA_BULK_ROLE)            oca_client_set_role(c, uid, m->bulk.role);
    else if (m->bulk.op == OCA_BULK_DEACTIVATE) oca_client_remove_user(c, uid);
    else                                        oca_client_enable_user(c, uid);
}

void oca_client_enable_user(oca_client *c, uint64_t user_id) {
    if (!c || !user_id) return;
    c->model.reset_token[0] = '\0';
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_ENABLE_USER);
    if (!cmd) return;
    cmd->channel_id = user_id;   /* reused as the target user id */
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_webhooks(oca_client *c, uint64_t channel_id) {
    if (!c || !channel_id) return;
    oca_model_weblist_begin(&c->model, channel_id);   /* open overlay + clear prior */
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_WEBHOOKS);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_close_webhooks(oca_client *c) {
    if (!c) return;
    oca_model_close_weblist(&c->model);
}

void oca_client_create_webhook(oca_client *c, uint64_t channel_id, const char *label) {
    if (!c || !channel_id || !label || !label[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CREATE_WEBHOOK);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->body = strdup(label);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_delete_webhook(oca_client *c, uint64_t webhook_id) {
    if (!c || !webhook_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_DELETE_WEBHOOK);
    if (!cmd) return;
    cmd->message_id = webhook_id;   /* reused as the webhook id */
    oca_queue_push(&c->cmds, cmd);
}

/* outstanding invites. No arguments — the server decides what "outstanding"
 * means (not consumed, not expired) so two clients cannot disagree about it. */
void oca_client_list_invites(oca_client *c) {
    if (!c) return;
    oca_model_invites_begin(&c->model);   /* clears any prior list, marks it loading */
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_INVITES);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_revoke_invite(oca_client *c, uint64_t invite_id) {
    if (!c || !invite_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_REVOKE_INVITE);
    if (!cmd) return;
    cmd->message_id = invite_id;
    oca_queue_push(&c->cmds, cmd);
}

/* Disable is reversible and rotate is not — the old token dies the moment
 * the new one is minted, which is the point of rotating a leaked one. */
void oca_client_set_webhook_state(oca_client *c, uint64_t webhook_id, int disabled) {
    if (!c || !webhook_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_WEBHOOK_STATE);
    if (!cmd) return;
    cmd->message_id = webhook_id;
    cmd->op = disabled ? 1 : 0;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_rotate_webhook(oca_client *c, uint64_t webhook_id) {
    if (!c || !webhook_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_ROTATE_WEBHOOK);
    if (!cmd) return;
    cmd->message_id = webhook_id;
    oca_queue_push(&c->cmds, cmd);
}

/* Mute (REQ-137). Independent of the notification level: the daemon keeps
 * them in separate columns for the same reason. */
void oca_client_set_closed(oca_client *c, uint64_t channel_id, int closed) {
    if (!c || !channel_id) return;
    oca_channel *ch = oca_model_channel(&c->model, channel_id);
    if (ch) ch->closed = closed ? 1 : 0;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_CLOSED);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->op = closed ? 1 : 0;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_mute(oca_client *c, uint64_t channel_id, int muted, uint32_t minutes) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_MUTE);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->op = muted ? 1 : 0;
    cmd->message_id = muted ? minutes : 0;   /* the minutes, as SET_SNOOZE carries them */
    oca_queue_push(&c->cmds, cmd);
}

/* The global notification default (REQ-134). */
void oca_client_set_notify_default(oca_client *c, uint8_t level) {
    if (!c || level > OCW_NOTIFY_NONE) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_NOTIFY_DEFAULT);
    if (!cmd) return;
    cmd->op = level;
    oca_queue_push(&c->cmds, cmd);
}

/* Upload an image and make it my avatar. Same transfer machinery as any
 * upload — chunking, window, size cap — but the finished attachment is claimed with
 * SET_AVATAR rather than posted. `channel_id` is where the bytes are uploaded (the
 * wire requires one); nothing is posted there. */
void oca_client_upload_avatar(oca_client *c, uint64_t channel_id, const char *path) {
    if (!c || !path || !path[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_UPLOAD);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->op = 1;                       /* purpose: avatar */
    cmd->xfer_tag = next_xfer_tag();
    cmd->body = strdup(path);
    oca_queue_push(&c->cmds, cmd);
}

/* User groups (REQ-307-309). */
void oca_client_list_groups(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_GROUPS);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

static void group_text_cmd(oca_client *c, int type, uint64_t group_id, const char *handle,
                           const char *name, const char *description) {
    if (!c || !handle || !handle[0]) return;
    oca_cmd *cmd = oca_cmd_new(type);
    if (!cmd) return;
    cmd->message_id = group_id;
    cmd->body = strdup(handle);
    cmd->body2 = strdup(name && name[0] ? name : handle);
    cmd->body3 = strdup(description ? description : "");
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_create_group(oca_client *c, const char *handle, const char *name, const char *description) {
    group_text_cmd(c, OCA_CMD_CREATE_GROUP, 0, handle, name, description);
}

void oca_client_update_group(oca_client *c, uint64_t group_id, const char *handle, const char *name,
                            const char *description) {
    if (!group_id) return;
    group_text_cmd(c, OCA_CMD_UPDATE_GROUP, group_id, handle, name, description);
}

void oca_client_delete_group(oca_client *c, uint64_t group_id) {
    if (!c || !group_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_DELETE_GROUP);
    if (!cmd) return;
    cmd->message_id = group_id;
    oca_queue_push(&c->cmds, cmd);
}

/* More than a command holds goes as several. */
void oca_client_group_members(oca_client *c, uint64_t group_id, int add, const uint64_t *user_ids, int n) {
    if (!c || !group_id || !user_ids) return;
    for (int at = 0; at < n; ) {
        oca_cmd *cmd = oca_cmd_new(add ? OCA_CMD_GROUP_ADD_MEMBERS : OCA_CMD_GROUP_REMOVE_MEMBERS);
        if (!cmd) return;
        cmd->message_id = group_id;
        while (at < n && cmd->n_uids < OCW_MAX_CALL_INVITES) cmd->uids[cmd->n_uids++] = user_ids[at++];
        oca_queue_push(&c->cmds, cmd);
    }
}

void oca_client_channel_group(oca_client *c, uint64_t channel_id, uint64_t group_id, int add) {
    if (!c || !channel_id || !group_id) return;
    oca_cmd *cmd = oca_cmd_new(add ? OCA_CMD_CHANNEL_ADD_GROUP : OCA_CMD_CHANNEL_REMOVE_GROUP);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = group_id;
    oca_queue_push(&c->cmds, cmd);
}

/* Custom emoji (REQ-072). */
void oca_client_list_emoji(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_EMOJI);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_delete_emoji(oca_client *c, const char *name) {
    if (!c || !name || !name[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_DELETE_EMOJI);
    if (!cmd) return;
    cmd->body = strdup(name);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_rename_emoji(oca_client *c, const char *name, const char *new_name) {
    if (!c || !name || !name[0] || !new_name || !new_name[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_RENAME_EMOJI);
    if (!cmd) return;
    cmd->body = strdup(name);
    cmd->body2 = strdup(new_name);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_upload_emoji(oca_client *c, uint64_t channel_id, const char *name, const char *path) {
    if (!c || !name || !name[0] || !path || !path[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_UPLOAD);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->op = 2;                       /* purpose: custom emoji */
    cmd->xfer_tag = next_xfer_tag();
    cmd->body = strdup(path);
    cmd->body2 = strdup(name);         /* claimed with this name when it lands */
    oca_queue_push(&c->cmds, cmd);
}

/* A group DM (REQ-056). */
void oca_client_open_group_dm(oca_client *c, const uint64_t *user_ids, int n) {
    if (!c || !user_ids || n < 2) return;
    if (n > 8) n = 8;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_OPEN_GROUP_DM);
    if (!cmd) return;
    for (int i = 0; i < n; i++) cmd->gids[i] = user_ids[i];
    cmd->n_gids = n;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_add_to_dm(oca_client *c, uint64_t channel_id, uint8_t history, const uint64_t *user_ids, int n) {
    if (!c || !channel_id || !user_ids || n < 1) return;
    if (n > (int)OCW_MAX_GROUP_DM) n = (int)OCW_MAX_GROUP_DM;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_ADD_TO_DM);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->op = history;
    for (int i = 0; i < n; i++) cmd->gids[i] = user_ids[i];
    cmd->n_gids = n;
    oca_queue_push(&c->cmds, cmd);
}

/* The avatar. */
void oca_client_set_avatar(oca_client *c, uint64_t attachment_id) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_AVATAR);
    if (!cmd) return;
    cmd->message_id = attachment_id;
    oca_queue_push(&c->cmds, cmd);
}

/* Mark unread (REQ-235). `message_id` is where reading resumes; 0 marks the
 * whole conversation unread. Deliberately not oca_client_mark_read's path, which may
 * only ever advance the cursor. */
void oca_client_set_read_cursor(oca_client *c, uint64_t channel_id, uint64_t message_id) {
    if (!c || !channel_id) return;
    /* At once here, so the badge and the divider need not wait for the round
     * trip; the daemon's READ_CURSOR repeats it on every device of this user. */
    oca_model_set_read_marker(&c->model, channel_id, message_id);
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_READ_CURSOR);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    oca_queue_push(&c->cmds, cmd);
}

/* Custom status (REQ-241/122). Empty text clears it; `expires_at` 0 means
 * "until I change it". The DAEMON enforces expiry — a client that is not running
 * cannot clear its own status, so it must not be the thing that decides. */
/* REQ-182: my own live sessions. */
void oca_client_list_sessions(oca_client *c) {
    if (!c) return;
    oca_model_sessions_begin(&c->model);
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_SESSIONS);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

/* REQ-182: sign one of them out. */
void oca_client_revoke_session(oca_client *c, uint64_t session_id) {
    if (!c || !session_id) return;
    oca_model_sessions_begin(&c->model);   /* the answer is the list again */
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_REVOKE_SESSION);
    if (!cmd) return;
    cmd->message_id = session_id;
    oca_queue_push(&c->cmds, cmd);
}

/* the exact channel census for the Files view. */
void oca_client_list_file_channels(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_FILE_CHANNELS);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_status(oca_client *c, const char *emoji, const char *text,
                          uint64_t expires_at) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_STATUS);
    if (!cmd) return;
    cmd->body  = strdup(emoji ? emoji : "");
    cmd->body2 = strdup(text ? text : "");
    cmd->message_id = expires_at;
    oca_queue_push(&c->cmds, cmd);
}

/* Profile fields (REQ-240). One call for the whole screen, because they are
 * edited and committed together — a field-at-a-time API would let Cancel mean
 * "some of it stuck".
 *
 * The five are packed \x1f-separated into `body` rather than given five slots on
 * oca_cmd: the envelope is shared by every command type, and PROFILE_INFO
 * already packs the same way in the other direction (net.c). Unpacked where it
 * is encoded, so the two halves are read together. */
void oca_client_set_profile(oca_client *c, const char *full_name, const char *title,
                           const char *pronouns, const char *phone,
                           const char *timezone, const char *voice_id,
                           const char *pronunciation) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_PROFILE);
    if (!cmd) return;
    char packed[640];
    /* An empty voice keeps the one in place (REQ-292), which is what a frontend
     * without a voice picker sends -- unlike the other fields, where empty is
     * the user clearing them. */
    snprintf(packed, sizeof packed, "%s\x1f%s\x1f%s\x1f%s\x1f%s\x1f%s\x1f%s",
             full_name ? full_name : "", title ? title : "",
             pronouns ? pronouns : "", phone ? phone : "",
             timezone ? timezone : "", voice_id ? voice_id : "",
             pronunciation ? pronunciation : "");
    cmd->body = strdup(packed);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_profile_field(oca_client *c, uint64_t field_id, int op, int kind,
                                 uint16_t position, const char *label, const char *section) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_PROFILE_FIELD);
    if (!cmd) return;
    cmd->message_id = field_id;
    cmd->op = (uint8_t)op;
    cmd->scope = (uint8_t)kind;
    cmd->uses = position;
    cmd->body = strdup(label ? label : "");
    cmd->body2 = strdup(section ? section : "");
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_profile_field_value(oca_client *c, uint64_t field_id, const char *value) {
    if (!c || !field_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_PROFILE_FIELD_VALUE);
    if (!cmd) return;
    cmd->message_id = field_id;
    cmd->body = strdup(value ? value : "");
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_out_of_office(oca_client *c, uint64_t start_ms, uint64_t end_ms, const char *message) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_OUT_OF_OFFICE);
    if (!cmd) return;
    cmd->start_ms = start_ms;
    cmd->end_ms = end_ms;
    char m[OCW_OOO_MESSAGE_MAX + 1];
    snprintf(m, sizeof m, "%s", message ? message : "");   /* the wire's bound */
    cmd->body = strdup(m);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_get_profile(oca_client *c, uint64_t user_id) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_GET_PROFILE);
    if (!cmd) return;
    cmd->channel_id = user_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_voice(oca_client *c, const char *voice_id) {
    if (!c || !voice_id || !voice_id[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_VOICE);
    if (!cmd) return;
    cmd->body = strdup(voice_id);
    oca_queue_push(&c->cmds, cmd);
}

uint64_t oca_client_upload(oca_client *c, uint64_t channel_id, const char *path) {
    if (!c || !channel_id || !path || !path[0]) return 0;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_UPLOAD);
    if (!cmd) return 0;
    cmd->xfer_tag = next_xfer_tag();
    cmd->channel_id = channel_id;
    cmd->body = strdup(path);
    uint64_t tag = cmd->xfer_tag;
    oca_queue_push(&c->cmds, cmd);
    return tag;
}

uint64_t oca_client_post_files(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                              const char *const *paths, size_t n_paths, const char *text,
                              int also_channel) {
    if (!paths || n_paths == 0 || n_paths > OCW_MAX_ATTACH) return 0;
    oca_post_item items[OCW_MAX_ATTACH];
    memset(items, 0, sizeof items);
    for (size_t i = 0; i < n_paths; i++) items[i].path = paths[i];
    return oca_client_post_items(c, channel_id, thread_root, items, n_paths, text, also_channel);
}

uint64_t oca_client_post_items(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                              const oca_post_item *items, size_t n_items, const char *text,
                              int also_channel) {
    if (!c || !channel_id || !items || n_items == 0 || n_items > OCW_MAX_ATTACH) return 0;
    for (size_t i = 0; i < n_items; i++) {
        const oca_post_item *it = &items[i];
        int file = it->path && it->path[0];
        int mem = it->data && it->len && it->name && it->name[0];
        if (file == mem) return 0;                   /* exactly one of the two */
        if (mem && it->len > OCW_MAX_ATTACHMENT_SIZE) return 0;
    }
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_POST_FILES);
    if (!cmd) return 0;
    cmd->xfer_tag = next_xfer_tag();
    cmd->channel_id = channel_id;
    cmd->message_id = thread_root;
    cmd->also_channel = (thread_root && also_channel) ? 1 : 0;
    cmd->body = strdup(text ? text : "");
    if (!cmd->body) { oca_cmd_free(cmd); return 0; }
    for (size_t i = 0; i < n_items; i++) {
        const oca_post_item *it = &items[i];
        if (it->data) {
            cmd->paths[i] = strdup(it->name);
            cmd->mem[i] = malloc(it->len);
            if (cmd->mem[i]) { memcpy(cmd->mem[i], it->data, it->len); cmd->mem_len[i] = it->len; }
            cmd->n_paths++;
            if (!cmd->paths[i] || !cmd->mem[i]) { oca_cmd_free(cmd); return 0; }
        } else {
            cmd->paths[i] = strdup(it->path);
            cmd->n_paths++;
            if (!cmd->paths[i]) { oca_cmd_free(cmd); return 0; }
        }
        if (it->alt && it->alt[0]) {
            cmd->alts[i] = strndup(it->alt, OCW_ALT_TEXT_MAX);
            if (!cmd->alts[i]) { oca_cmd_free(cmd); return 0; }
        }
    }
    uint64_t tag = cmd->xfer_tag;
    oca_queue_push(&c->cmds, cmd);
    return tag;
}

void oca_client_download(oca_client *c, uint64_t attachment_id, const char *dest_path) {
    if (!c || !attachment_id || !dest_path || !dest_path[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_DOWNLOAD);
    if (!cmd) return;
    cmd->message_id = attachment_id;   /* reused as the attachment id */
    cmd->xfer_tag = attachment_id;
    cmd->body = strdup(dest_path);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_export(oca_client *c, uint64_t attachment_id, const char *dest_path) {
    if (!c || !attachment_id || !dest_path || !dest_path[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_EXPORT);
    if (!cmd) return;
    cmd->message_id = attachment_id;   /* reused as the attachment id */
    cmd->xfer_tag = OCA_EXPORT_TAG(attachment_id);
    cmd->body = strdup(dest_path);
    oca_queue_push(&c->cmds, cmd);
}

void oca_export_copy_name(const char *video_name, char *out, size_t cap) {
    if (!out || !cap) return;
    const char *n = video_name && video_name[0] ? video_name : "video.mp4";
    size_t len = strlen(n);
    int has_ext = len >= 4 && n[len - 4] == '.' && (n[len - 3] | 0x20) == 'm' &&
                  (n[len - 2] | 0x20) == 'p' && n[len - 1] == '4';
    snprintf(out, cap, "%.*s-compatible.mp4", (int)(has_ext ? len - 4 : len), n);
}

void oca_client_fetch_attachment(oca_client *c, uint64_t attachment_id) {
    if (!c || !attachment_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_FETCH);
    if (!cmd) return;
    cmd->message_id = attachment_id;
    cmd->xfer_tag = attachment_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_create_agent(oca_client *c, const char *name, const char *token_name, const char *scopes) {
    if (!c || !name || !name[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CREATE_AGENT);
    if (!cmd) return;
    cmd->body = strdup(name);
    cmd->body2 = strdup(token_name ? token_name : "");
    cmd->body3 = strdup(scopes ? scopes : "");
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_mint_agent_token(oca_client *c, uint64_t agent_id, const char *name, const char *scopes) {
    if (!c || !agent_id || !name || !name[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_MINT_AGENT_TOKEN);
    if (!cmd) return;
    cmd->message_id = agent_id;
    cmd->body = strdup(name);
    cmd->body3 = strdup(scopes ? scopes : "");
    oca_queue_push(&c->cmds, cmd);
}

static void agent_cmd(oca_client *c, int type, uint64_t agent_id, uint64_t token_id) {
    if (!c || !agent_id) return;
    oca_cmd *cmd = oca_cmd_new(type);
    if (!cmd) return;
    cmd->message_id = agent_id;
    cmd->channel_id = token_id;   /* reused as the token's id */
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_remove_agent(oca_client *c, uint64_t agent_id) { agent_cmd(c, OCA_CMD_REMOVE_AGENT, agent_id, 0); }
void oca_client_list_agent_tokens(oca_client *c, uint64_t agent_id) { agent_cmd(c, OCA_CMD_LIST_AGENT_TOKENS, agent_id, 0); }
void oca_client_revoke_agent_token(oca_client *c, uint64_t agent_id, uint64_t token_id) {
    if (token_id) agent_cmd(c, OCA_CMD_REVOKE_AGENT_TOKEN, agent_id, token_id);
}

void oca_client_get_release_notes(oca_client *c, const char *build_id) {
    if (!c || !build_id || !build_id[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_RELEASE_NOTES);
    if (!cmd) return;
    cmd->body = strdup(build_id);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_connection_code(oca_client *c, const char *code) {
    if (!c || !code || !code[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CONNECTION_CODE);
    if (!cmd) return;
    cmd->body = strdup(code);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_connection_decide(oca_client *c, const char *code, int approve, uint32_t lifetime_days) {
    if (!c || !code || !code[0]) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CONNECTION_DECIDE);
    if (!cmd) return;
    cmd->body = strdup(code);
    cmd->op = (uint8_t)(approve ? 1 : 0);
    cmd->message_id = lifetime_days;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_connections(oca_client *c, int everyone) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_CONNECTIONS);
    if (!cmd) return;
    cmd->op = (uint8_t)(everyone ? 1 : 0);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_revoke_connection(oca_client *c, uint64_t connection_id, int everyone) {
    if (!c || !connection_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_REVOKE_CONNECTION);
    if (!cmd) return;
    cmd->message_id = connection_id;
    cmd->op = (uint8_t)(everyone ? 1 : 0);
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_create_outgoing_webhook(oca_client *c, const char *url, const char *events,
                                       const uint64_t *channels, size_t n_channels) {
    if (!c || !url || !url[0] || !events) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CREATE_OUTWH);
    if (!cmd) return;
    char ids[OCW_OUTWH_MAX_CHANNELS * 21 + 1] = "";
    size_t at = 0;
    for (size_t i = 0; i < n_channels && i < OCW_OUTWH_MAX_CHANNELS; i++) {
        int k = snprintf(ids + at, sizeof ids - at, "%s%llu", at ? " " : "", (unsigned long long)channels[i]);
        if (k < 0 || (size_t)k >= sizeof ids - at) break;
        at += (size_t)k;
    }
    cmd->body = strdup(url);
    cmd->body2 = strdup(events);
    cmd->body3 = strdup(ids);
    oca_queue_push(&c->cmds, cmd);
}

static void outwh_cmd(oca_client *c, int type, uint64_t id, uint64_t arg) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(type);
    if (!cmd) return;
    cmd->message_id = id;
    cmd->channel_id = arg;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_outgoing_webhooks(oca_client *c) { outwh_cmd(c, OCA_CMD_LIST_OUTWH, 0, 0); }

void oca_client_list_apps(oca_client *c) { outwh_cmd(c, OCA_CMD_LIST_APPS, 0, 0); }

void oca_client_app_commands(oca_client *c, uint64_t channel_id) {
    if (!c || !channel_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_APP_COMMANDS);
    if (!cmd) return;
    cmd->channel_id = channel_id;
    oca_queue_push(&c->cmds, cmd);
}

static int app_run(oca_client *c, uint64_t ch, uint64_t thread, uint64_t msg, uint64_t install, uint8_t kind, const char *text) {
    if (!c || !ch || !text || !*text || strlen(text) > OCW_MAX_BODY_SIZE) return -1;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_APP_RUN);
    if (!cmd || !(cmd->body = strdup(text))) { oca_cmd_free(cmd); return -1; }
    cmd->channel_id = ch;
    cmd->app_thread = thread;
    cmd->message_id = msg;
    cmd->app_install = install;
    cmd->app_kind = kind;
    oca_queue_push(&c->cmds, cmd);
    return 0;
}

int oca_client_app_command(oca_client *c, uint64_t channel_id, uint64_t thread_root, const char *line) {
    if (!line || line[0] != '/') return -1;
    return app_run(c, channel_id, thread_root, 0, 0, OCW_APP_RUN_COMMAND, line);
}

int oca_client_app_shortcut(oca_client *c, uint64_t channel_id, uint64_t message_id, uint64_t install_id, const char *callback_id) {
    return app_run(c, channel_id, 0, message_id, install_id, message_id ? OCW_APP_RUN_MESSAGE : OCW_APP_RUN_GLOBAL, callback_id);
}
int oca_client_app_action(oca_client *c, uint64_t channel_id, uint64_t message_id, uint64_t view_id, unsigned block, int el, const char *value) {
    if (!c || block > 0xFFFF || el < -1 || el > 0x7FFF || (!view_id && (!channel_id || !message_id))) return -1;
    if (value && strlen(value) > OCW_BLOCKS_MAX) return -1;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_APP_ACTION);
    if (!cmd || !(cmd->body = strdup(value ? value : ""))) { oca_cmd_free(cmd); return -1; }
    cmd->app_kind = view_id ? OCW_APP_SURFACE_VIEW : OCW_APP_SURFACE_MESSAGE;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    cmd->app_install = view_id;
    cmd->app_block = (uint16_t)block;
    cmd->app_el = (int16_t)el;
    oca_queue_push(&c->cmds, cmd);
    return 0;
}

uint32_t oca_client_app_options(oca_client *c, uint64_t channel_id, uint64_t message_id, uint64_t view_id, unsigned block, int el,
                                const char *query) {
    static uint32_t next;
    if (!c || block > 0xFFFF || el < -1 || el > 0x7FFF || (!view_id && (!channel_id || !message_id))) return 0;
    if (query && strlen(query) > 2000) return 0;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_APP_OPTIONS);
    if (!cmd || !(cmd->body = strdup(query ? query : ""))) { oca_cmd_free(cmd); return 0; }
    if (++next == 0) next = 1;
    cmd->req_id = next;
    cmd->app_kind = view_id ? OCW_APP_SURFACE_VIEW : OCW_APP_SURFACE_MESSAGE;
    cmd->channel_id = channel_id;
    cmd->message_id = message_id;
    cmd->app_install = view_id;
    cmd->app_block = (uint16_t)block;
    cmd->app_el = (int16_t)el;
    oca_queue_push(&c->cmds, cmd);
    return next;
}

int oca_client_view_submit(oca_client *c, uint64_t view_id, int closed, const char *values) {
    if (!c || !view_id || (values && strlen(values) > OCW_BLOCKS_MAX)) return -1;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_APP_VIEW_SUBMIT);
    if (!cmd || !(cmd->body = strdup(values ? values : ""))) { oca_cmd_free(cmd); return -1; }
    cmd->app_install = view_id;
    cmd->app_kind = closed ? 1 : 0;
    oca_queue_push(&c->cmds, cmd);
    return 0;
}

void oca_client_app_home(oca_client *c, uint64_t bot_user_id) {
    if (!c || !bot_user_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_APP_HOME);
    if (!cmd) return;
    cmd->app_install = bot_user_id;
    oca_queue_push(&c->cmds, cmd);
}

int oca_client_upload_app(oca_client *c, const uint8_t *pkg, size_t len) {
    if (!c || !pkg || !len || len > OCW_APP_PACKAGE_MAX) return -1;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_UPLOAD_APP);
    if (!cmd || !(cmd->blob = malloc(len))) { oca_cmd_free(cmd); return -1; }
    memcpy(cmd->blob, pkg, len);
    cmd->blob_len = len;
    oca_queue_push(&c->cmds, cmd);
    return 0;
}
void oca_client_decide_app(oca_client *c, uint64_t pending_id, int approve) {
    if (pending_id) outwh_cmd(c, OCA_CMD_DECIDE_APP, pending_id, approve ? 1 : 0);
}
void oca_client_uninstall_app(oca_client *c, uint64_t install_id) {
    if (install_id) outwh_cmd(c, OCA_CMD_UNINSTALL_APP, install_id, 0);
}
void oca_client_set_app_runtime(oca_client *c, uint64_t install_id, int on) {
    if (install_id) outwh_cmd(c, OCA_CMD_APP_RUNTIME, install_id, on ? 1 : 0);
}
int oca_client_set_app_secret(oca_client *c, uint64_t install_id, const char *name, const char *value) {
    if (!c || !install_id || !name || !*name || strlen(name) > OCW_APP_SECRET_NAME_MAX || !value ||
        strlen(value) > OCW_APP_SECRET_VALUE_MAX) return -1;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_APP_SECRET);
    if (!cmd) return -1;
    cmd->message_id = install_id;
    cmd->body = strdup(name);
    cmd->body2 = strdup(value);
    if (!cmd->body || !cmd->body2) { oca_cmd_free(cmd); return -1; }
    oca_queue_push(&c->cmds, cmd);
    return 0;
}
void oca_client_rotate_app_hook(oca_client *c, uint64_t install_id) {
    if (install_id) outwh_cmd(c, OCA_CMD_ROTATE_APP_HOOK, install_id, 0);
}
void oca_client_rotate_app_client_secret(oca_client *c, uint64_t install_id) {
    if (install_id) outwh_cmd(c, OCA_CMD_ROTATE_APP_CLIENT_SECRET, install_id, 0);
}
void oca_client_app_links(oca_client *c, int all) {
    if (c) outwh_cmd(c, OCA_CMD_APP_LINKS, 0, all ? 1 : 0);
}
int oca_client_app_link_revoke(oca_client *c, uint64_t install_id, uint64_t user_id, const char *provider) {
    if (!c || !install_id || !provider || !*provider || strlen(provider) > 63) return -1;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_APP_LINK_REVOKE);
    if (!cmd) return -1;
    cmd->message_id = install_id;
    cmd->channel_id = user_id;
    cmd->body = strdup(provider);
    if (!cmd->body) { oca_cmd_free(cmd); return -1; }
    oca_queue_push(&c->cmds, cmd);
    return 0;
}
void oca_client_app_grants(oca_client *c) {
    if (c) outwh_cmd(c, OCA_CMD_APP_GRANTS, 0, 0);
}
void oca_client_app_grant_revoke(oca_client *c, uint64_t install_id) {
    if (c && install_id) outwh_cmd(c, OCA_CMD_APP_GRANT_REVOKE, install_id, 0);
}
void oca_client_app_delegate(oca_client *c, int op, const char *key) {
    if (!c || op < OCW_APP_DELEGATE_LIST || op > OCW_APP_DELEGATE_REMOVE) return;
    if (op != OCW_APP_DELEGATE_LIST && (!key || !*key)) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_APP_DELEGATE);
    if (!cmd) return;
    cmd->channel_id = (uint64_t)op;
    cmd->body = strdup(key ? key : "");
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_app_code(oca_client *c, int op, const char *code) {
    if (!c || op < OCW_APP_CODE_FIND || op > OCW_APP_CODE_DECLINE || !code || !*code || strlen(code) > 32) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_APP_CODE);
    if (!cmd) return;
    cmd->channel_id = (uint64_t)op;
    cmd->body = strdup(code);
    oca_queue_push(&c->cmds, cmd);
}
void oca_client_set_outgoing_webhook(oca_client *c, uint64_t webhook_id, int enabled) {
    if (webhook_id) outwh_cmd(c, OCA_CMD_SET_OUTWH, webhook_id, enabled ? 1 : 0);
}
void oca_client_delete_outgoing_webhook(oca_client *c, uint64_t webhook_id) {
    if (webhook_id) outwh_cmd(c, OCA_CMD_DELETE_OUTWH, webhook_id, 0);
}

void oca_client_fetch_image(oca_client *c, uint64_t attachment_id, uint8_t rung) {
    if (!c || !attachment_id) return;
    if (rung != OCW_PREVIEW_RUNG_INLINE_WIRE && rung != OCW_PREVIEW_RUNG_EXPANDED_WIRE) {
        oca_client_fetch_attachment(c, attachment_id);
        return;
    }
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_FETCH_PREVIEW);
    if (!cmd) return;
    cmd->message_id = attachment_id;
    cmd->op = rung;
    cmd->xfer_tag = attachment_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_fetch_pdf(oca_client *c, uint64_t attachment_id) {
    oca_cmd *cmd = c && attachment_id ? oca_cmd_new(OCA_CMD_FETCH_PREVIEW) : NULL;
    if (!cmd) return;
    cmd->message_id = attachment_id;
    cmd->op = OCW_PREVIEW_RUNG_INLINE_WIRE;
    cmd->pdf = 1;
    cmd->xfer_tag = attachment_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_fetch_page(oca_client *c, uint64_t attachment_id, uint32_t page) {
    oca_cmd *cmd = c && attachment_id ? oca_cmd_new(OCA_CMD_FETCH_PAGE) : NULL;
    if (!cmd) return;
    cmd->message_id = attachment_id;
    cmd->op = OCW_PREVIEW_RUNG_PAGE_WIRE;
    cmd->page = page;
    cmd->xfer_tag = attachment_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_drop_pages(oca_client *c, uint64_t attachment_id) {
    oca_cmd *cmd = c && attachment_id ? oca_cmd_new(OCA_CMD_DROP_PAGES) : NULL;
    if (!cmd) return;
    cmd->message_id = attachment_id;
    oca_queue_push(&c->cmds, cmd);
}

/* A recording's name that says whose and when, unique per recording, so a
 * saved copy does not overwrite the last one: "<DisplayName>-<what>-<YYYYMMDDHHMMSS>".
 * The name keeps letters, digits, '-' and '_'; anything else becomes '-'.
 * Heap; NULL when out of memory. */
static char *recording_name(oca_client *c, const char *what, const char *nobody) {
    const char *who = oca_model_user_name(&c->model, c->model.user_id);
    char safe[64]; size_t k = 0;
    for (const char *p = who ? who : ""; *p && k + 1 < sizeof safe; p++) {
        unsigned char ch = (unsigned char)*p;
        safe[k++] = (isalnum(ch) || ch == '-' || ch == '_') ? (char)ch : '-';
    }
    safe[k] = '\0';
    char stamp[16] = "";
    time_t now = ocs_clock_wall_s(); struct tm lt;
    if (ocs_localtime_r(&now, &lt)) strftime(stamp, sizeof stamp, "%Y%m%d%H%M%S", &lt);
    char base[112];
    if (safe[0]) snprintf(base, sizeof base, "%s-%s-%s", safe, what, stamp);
    else         snprintf(base, sizeof base, "%s-%s", nobody, stamp);
    return strdup(base);
}

uint64_t oca_client_post_video(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                              uint8_t *video, size_t video_len, uint8_t *poster, size_t poster_len,
                              uint32_t duration_ms, uint16_t width, uint16_t height,
                              const char *caption, int also_channel) {
    return oca_client_post_video_t(c, channel_id, thread_root, video, video_len, poster, poster_len,
                                   duration_ms, width, height, caption, also_channel, NULL);
}

uint64_t oca_client_post_video_t(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                                uint8_t *video, size_t video_len, uint8_t *poster, size_t poster_len,
                                uint32_t duration_ms, uint16_t width, uint16_t height,
                                const char *caption, int also_channel, const char *transcript) {
    oca_cmd *cmd = (c && channel_id && video && video_len && poster && poster_len)
                ? oca_cmd_new(OCA_CMD_POST_VIDEO) : NULL;
    if (!cmd) { free(video); free(poster); return 0; }
    cmd->xfer_tag = next_xfer_tag();
    cmd->channel_id = channel_id;
    cmd->message_id = thread_root;
    cmd->also_channel = (thread_root && also_channel) ? 1 : 0;
    cmd->body = strdup(caption ? caption : "");
    cmd->body2 = recording_name(c, "video", "video-message");   /* the uploads add .mp4 and .jpg */
    cmd->blob = video;   cmd->blob_len = video_len;
    cmd->blob2 = poster; cmd->blob2_len = poster_len;
    cmd->duration_ms = duration_ms;
    cmd->media_w = width; cmd->media_h = height;
    if (transcript && transcript[0] && strlen(transcript) <= OCW_TRANSCRIPT_MAX) cmd->body3 = strdup(transcript);
    uint64_t tag = cmd->xfer_tag;
    oca_queue_push(&c->cmds, cmd);
    return tag;
}

uint64_t oca_client_post_audio_clip(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                                    uint8_t *mp4, size_t len, uint32_t duration_ms, const char *caption,
                                    int also_channel) {
    oca_cmd *cmd = (c && channel_id && mp4 && len && duration_ms && duration_ms <= OCW_MEDIA_MAX_DURATION_MS)
                ? oca_cmd_new(OCA_CMD_POST_AUDIO_CLIP) : NULL;
    if (!cmd) { free(mp4); return 0; }
    cmd->xfer_tag = next_xfer_tag();
    cmd->channel_id = channel_id;
    cmd->message_id = thread_root;
    cmd->also_channel = (thread_root && also_channel) ? 1 : 0;
    cmd->body = strdup(caption ? caption : "");
    cmd->body2 = recording_name(c, "audio", "audio-clip");   /* the upload adds .m4a */
    cmd->blob = mp4; cmd->blob_len = len;
    cmd->duration_ms = duration_ms;
    uint64_t tag = cmd->xfer_tag;
    oca_queue_push(&c->cmds, cmd);
    return tag;
}

static oca_cmd *snippet_cmd(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                            const char *title, const char *language, const char *text) {
    size_t n = text ? strlen(text) : 0;
    if (!c || !channel_id || n == 0 || n > OCW_SNIPPET_MAX_SIZE) return NULL;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_POST_SNIPPET);
    if (!cmd) return NULL;
    cmd->blob = malloc(n);
    if (!cmd->blob) { oca_cmd_free(cmd); return NULL; }
    memcpy(cmd->blob, text, n);
    cmd->blob_len = n;
    cmd->xfer_tag = next_xfer_tag();
    cmd->channel_id = channel_id;
    cmd->message_id = thread_root;
    cmd->body = strdup("");
    /* Cut to the caps on a character boundary; the daemon refuses longer. */
    char t[OCW_SNIPPET_TITLE_MAX + 1], l[OCW_SNIPPET_LANG_MAX + 1];
    const char *src = (title && title[0]) ? title : "Snippet";
    snprintf(t, sizeof t, "%s", src);
    if (strlen(src) > OCW_SNIPPET_TITLE_MAX) {
        /* Cut: back to the start of the character the cut fell in. */
        size_t tl = OCW_SNIPPET_TITLE_MAX;
        while (tl > 0 && ((unsigned char)src[tl] & 0xC0) == 0x80) tl--;
        t[tl] = '\0';
    }
    snprintf(l, sizeof l, "%s", language ? language : "");
    cmd->body2 = strdup(t);
    cmd->body3 = strdup(l);
    return cmd;
}

uint64_t oca_client_post_snippet(oca_client *c, uint64_t channel_id, uint64_t thread_root,
                                const char *title, const char *language, const char *text) {
    oca_cmd *cmd = snippet_cmd(c, channel_id, thread_root, title, language, text);
    if (!cmd) return 0;
    uint64_t tag = cmd->xfer_tag;
    oca_queue_push(&c->cmds, cmd);
    return tag;
}

uint64_t oca_client_edit_snippet(oca_client *c, uint64_t channel_id, uint64_t message_id, uint64_t attachment_id,
                                const char *title, const char *language, const char *text) {
    if (!message_id || !attachment_id) return 0;
    oca_cmd *cmd = snippet_cmd(c, channel_id, 0, title, language, text);
    if (!cmd) return 0;
    cmd->edit_message_id = message_id;
    cmd->edit_attachment_id = attachment_id;
    uint64_t tag = cmd->xfer_tag;
    oca_queue_push(&c->cmds, cmd);
    return tag;
}

uint64_t oca_client_fetch_media(oca_client *c, uint64_t attachment_id) {
    if (!c || !attachment_id) return 0;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_FETCH);
    if (!cmd) return 0;
    cmd->message_id = attachment_id;
    cmd->op = 1;                       /* a video: the attachment ceiling, not the inline one */
    cmd->xfer_tag = attachment_id;
    oca_queue_push(&c->cmds, cmd);
    return attachment_id;
}

void oca_client_cancel_transfer(oca_client *c, uint64_t tag) {
    if (!c || !tag) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_CANCEL_TRANSFER);
    if (!cmd) return;
    cmd->xfer_tag = tag;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_logout(oca_client *c, uint8_t scope) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LOGOUT);
    if (!cmd) return;
    cmd->op = scope;
    oca_queue_push(&c->cmds, cmd);
}

int oca_client_outbox_pending(oca_client *c) {
    return c ? oca_net_outbox_pending(c->net) : 0;
}

int oca_client_pages_direct(oca_client *c) {
    return c ? oca_net_pages_direct(c->net) : 0;
}

int oca_client_open_page(oca_client *c, const char *page, const char *query, char *url, size_t cap) {
    return c ? oca_net_open_page(c->net, page, query, url, cap) : -1;
}

void oca_client_cancel_signin(oca_client *c) {
    if (c && c->net) oca_net_cancel_signin(c->net);
}

int oca_fingerprint_from_hex(const char *hex, unsigned char fp[32]) {
    if (!hex || strlen(hex) != 64) return -1;
    for (int i = 0; i < 32; i++) {
        unsigned v = 0;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1) return -1;
        fp[i] = (unsigned char)v;
    }
    return 0;
}

int oca_fingerprint_format(const char *hex, int per_line, char *out, size_t cap) {
    unsigned char fp[32];
    if (oca_fingerprint_from_hex(hex, fp) != 0 || cap < 32 * 3) return -1;
    size_t o = 0;
    for (int i = 0; i < 32; i++) {
        if (i) out[o++] = (per_line > 0 && i % per_line == 0) ? '\n' : ':';
        o += (size_t)snprintf(out + o, cap - o, "%02X", fp[i]);
    }
    out[o] = '\0';
    return 0;
}

int oca_client_trust_cert(oca_client *c, const char *fp_hex) {
    unsigned char fp[32];
    if (!c || !c->net || oca_fingerprint_from_hex(fp_hex, fp) != 0) return -1;
    oca_net_trust_cert(c->net, fp);
    oca_net_reconnect(c->net);               /* try again now, not after the back-off */
    return 0;
}

void oca_client_reconnect(oca_client *c) {
    if (c) oca_net_reconnect(c->net);
}

void oca_client_stop(oca_client *c) {
    if (!c) return;
    oca_net_stop(c->net);   /* signals QUIT, joins the thread */

    /* Drain and free any events the thread left in the queue. */
    oca_ev *e;
    while ((e = oca_queue_try_pop(&c->events)) != NULL) oca_ev_free(e);
    /* Free any unsent commands still queued. */
    oca_cmd *cmd;
    while ((cmd = oca_queue_try_pop(&c->cmds)) != NULL) oca_cmd_free(cmd);

    oca_queue_destroy(&c->events);
    oca_queue_destroy(&c->cmds);
    oca_model_free(&c->model);
    free(c->un);
    free(c->un_name);
    free(c);
}

uint64_t oca_client_cmds_sent(oca_client *c) { return c ? oca_queue_pushed(&c->cmds) : 0; }

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
int oca_client_idle_harness(oca_client *c) { return !c || oca_net_idle_harness(c->net); }
int oca_client_transfers_harness(oca_client *c) { return c ? oca_net_transfers_harness(c->net) : 0; }
#endif

void oca_client_sync(oca_client *c, uint64_t token) {
    if (!c || !token) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SYNC);
    if (!cmd) return;
    cmd->message_id = token;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_reminder(oca_client *c, uint64_t id, uint8_t op, uint64_t to_user, uint64_t to_channel,
                             uint64_t message_id, uint64_t at_ms, uint8_t repeat, const char *text) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_REMINDER);
    if (!cmd) return;
    cmd->message_id = id; cmd->op = op; cmd->uids[0] = to_user; cmd->n_uids = 1; cmd->channel_id = to_channel;
    cmd->parent_id = message_id; cmd->start_ms = at_ms; cmd->scope = repeat;
    cmd->body = strdup(text ? text : "");
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_list_deleted_files(oca_client *c) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_LIST_DELETED_FILES);
    if (cmd) oca_queue_push(&c->cmds, cmd);
}

void oca_client_restore_file(oca_client *c, uint64_t attachment_id) {
    if (!c || !attachment_id) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_RESTORE_FILE);
    if (!cmd) return;
    cmd->message_id = attachment_id;
    oca_queue_push(&c->cmds, cmd);
}

void oca_client_set_linkifier(oca_client *c, uint64_t id, int op, uint16_t position, const char *pattern, const char *address) {
    if (!c) return;
    oca_cmd *cmd = oca_cmd_new(OCA_CMD_SET_LINKIFIER);
    if (!cmd) return;
    cmd->message_id = id; cmd->op = op; cmd->uses = position;   /* the position */
    cmd->body = strdup(pattern ? pattern : "");
    cmd->body2 = strdup(address ? address : "");
    oca_queue_push(&c->cmds, cmd);
}
