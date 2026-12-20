/*
 * OpenChime wire protocol v1 — frame codec implementation.
 * See protocol.h and docs/details/PROTOCOL.md.
 */

#include "ocw/protocol.h"

#include <string.h>
#include <strings.h>

/* --- Buffers ------------------------------------------------------------ */

void ocw_wbuf_init(ocw_wbuf *w, uint8_t *data, size_t cap) {
    w->data = data;
    w->cap = cap;
    w->len = 0;
    w->overflow = 0;
}

void ocw_rbuf_init(ocw_rbuf *r, const uint8_t *data, size_t len) {
    r->data = data;
    r->len = len;
    r->pos = 0;
    r->underflow = 0;
}

ocw_slice ocw_slice_str(const char *s) {
    ocw_slice v;
    v.ptr = (const uint8_t *)s;
    v.len = s ? strlen(s) : 0;
    return v;
}

/* Reserve `n` writable bytes, returning a pointer to them or NULL (and marking
 * overflow) if they don't fit. */
static uint8_t *w_reserve(ocw_wbuf *w, size_t n) {
    if (w->overflow || n > w->cap - w->len) {
        w->overflow = 1;
        return NULL;
    }
    uint8_t *p = w->data + w->len;
    w->len += n;
    return p;
}

void ocw_w_u8(ocw_wbuf *w, uint8_t v) {
    uint8_t *p = w_reserve(w, 1);
    if (p) p[0] = v;
}

void ocw_w_u16(ocw_wbuf *w, uint16_t v) {
    uint8_t *p = w_reserve(w, 2);
    if (p) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
}

void ocw_w_u32(ocw_wbuf *w, uint32_t v) {
    uint8_t *p = w_reserve(w, 4);
    if (p) {
        p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
        p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
    }
}

void ocw_w_u64(ocw_wbuf *w, uint64_t v) {
    uint8_t *p = w_reserve(w, 8);
    if (p) {
        p[0] = (uint8_t)(v >> 56); p[1] = (uint8_t)(v >> 48);
        p[2] = (uint8_t)(v >> 40); p[3] = (uint8_t)(v >> 32);
        p[4] = (uint8_t)(v >> 24); p[5] = (uint8_t)(v >> 16);
        p[6] = (uint8_t)(v >> 8);  p[7] = (uint8_t)v;
    }
}

/* Write a length-prefixed byte run. `width` is 2 (str) or 4 (lstr/bytes). A
 * str whose length exceeds the prefix width overflows the frame. */
static void w_lenpref(ocw_wbuf *w, ocw_slice s, int width) {
    if (width == 2) {
        if (s.len > 0xFFFFu) { w->overflow = 1; return; }
        ocw_w_u16(w, (uint16_t)s.len);
    } else {
        if (s.len > 0xFFFFFFFFu) { w->overflow = 1; return; }
        ocw_w_u32(w, (uint32_t)s.len);
    }
    uint8_t *p = w_reserve(w, s.len);
    if (p && s.len) memcpy(p, s.ptr, s.len);
}

void ocw_w_str(ocw_wbuf *w, ocw_slice s)   { w_lenpref(w, s, 2); }
void ocw_w_lstr(ocw_wbuf *w, ocw_slice s)  { w_lenpref(w, s, 4); }
void ocw_w_bytes(ocw_wbuf *w, ocw_slice s) { w_lenpref(w, s, 4); }

void ocw_w_idem(ocw_wbuf *w, const uint8_t idem[OCW_IDEM_SIZE]) {
    uint8_t *p = w_reserve(w, OCW_IDEM_SIZE);
    if (p) memcpy(p, idem, OCW_IDEM_SIZE);
}

/* Consume `n` bytes, returning a pointer to them or NULL (marking underflow). */
static const uint8_t *r_take(ocw_rbuf *r, size_t n) {
    if (r->underflow || n > r->len - r->pos) {
        r->underflow = 1;
        return NULL;
    }
    const uint8_t *p = r->data + r->pos;
    r->pos += n;
    return p;
}

uint8_t ocw_r_u8(ocw_rbuf *r) {
    const uint8_t *p = r_take(r, 1);
    return p ? p[0] : 0;
}

uint16_t ocw_r_u16(ocw_rbuf *r) {
    const uint8_t *p = r_take(r, 2);
    return p ? (uint16_t)(((uint16_t)p[0] << 8) | p[1]) : 0;
}

uint32_t ocw_r_u32(ocw_rbuf *r) {
    const uint8_t *p = r_take(r, 4);
    if (!p) return 0;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

uint64_t ocw_r_u64(ocw_rbuf *r) {
    const uint8_t *p = r_take(r, 8);
    if (!p) return 0;
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8)  | (uint64_t)p[7];
}

static ocw_slice r_lenpref(ocw_rbuf *r, int width) {
    ocw_slice s = {NULL, 0};
    size_t n = (width == 2) ? ocw_r_u16(r) : ocw_r_u32(r);
    const uint8_t *p = r_take(r, n);
    if (p) { s.ptr = p; s.len = n; }
    return s;
}

ocw_slice ocw_r_str(ocw_rbuf *r)   { return r_lenpref(r, 2); }
ocw_slice ocw_r_lstr(ocw_rbuf *r)  { return r_lenpref(r, 4); }
ocw_slice ocw_r_bytes(ocw_rbuf *r) { return r_lenpref(r, 4); }

void ocw_r_idem(ocw_rbuf *r, uint8_t idem[OCW_IDEM_SIZE]) {
    const uint8_t *p = r_take(r, OCW_IDEM_SIZE);
    if (p) memcpy(idem, p, OCW_IDEM_SIZE);
    else   memset(idem, 0, OCW_IDEM_SIZE);
}

/* --- Frame framing (PROTOCOL.md §2) ------------------------------------- */

/* Start a frame: reserve a placeholder length, then write version + msg_type.
 * Returns the byte offset of the length field for frame_end to backpatch. */
static size_t frame_begin(ocw_wbuf *w, uint16_t version, uint16_t msg_type) {
    size_t off = w->len;
    ocw_w_u32(w, 0); /* placeholder length */
    ocw_w_u16(w, version);
    ocw_w_u16(w, msg_type);
    return off;
}

/* Finish a frame: backpatch `length` = bytes after the length field, and
 * validate the total frame size against the wire limit.
 *
 * A frame that FAILS is taken back out of the buffer. Without that, a failure
 * left the buffer holding a frame whose length field was still the zero
 * placeholder, followed by however much payload had fitted -- and a caller that
 * sent `w.len` without checking the result (most of them do) put that on the
 * wire, where the peer read a zero-length frame and then parsed the stray
 * payload as the next header. One bad frame desynchronised the connection for
 * every frame after it. Rolled back, `w.len` only ever ends on a whole frame: an
 * unchecked caller sends nothing rather than something corrupt, and a buffer
 * holding earlier frames keeps them intact. `overflow` stays set, so nothing is
 * appended after a failure either. */
static ocw_result frame_end(ocw_wbuf *w, size_t length_off) {
    if (w->overflow) { w->len = length_off; return OCW_E_OVERFLOW; }
    size_t total = w->len - length_off;         /* 4 + version + msg_type + payload */
    size_t length = total - 4;                  /* value the length field carries */
    if (total > OCW_MAX_FRAME_SIZE) { w->len = length_off; return OCW_E_TOO_LARGE; }
    uint8_t *p = w->data + length_off;
    p[0] = (uint8_t)(length >> 24); p[1] = (uint8_t)(length >> 16);
    p[2] = (uint8_t)(length >> 8);  p[3] = (uint8_t)length;
    return OCW_OK;
}

ocw_result ocw_parse_frame(const uint8_t *data, size_t len,
                         ocw_header *hdr, ocw_rbuf *payload) {
    if (len < OCW_HEADER_SIZE) return OCW_E_MALFORMED;
    uint32_t length = ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
                      ((uint32_t)data[2] << 8)  | (uint32_t)data[3];
    if (length < OCW_LENGTH_MIN) return OCW_E_MALFORMED;
    if ((uint64_t)length + 4u > OCW_MAX_FRAME_SIZE) return OCW_E_TOO_LARGE;
    if (len < (size_t)length + 4u) return OCW_E_MALFORMED; /* incomplete frame */

    hdr->length = length;
    hdr->version  = (uint16_t)(((uint16_t)data[4] << 8) | data[5]);
    hdr->msg_type = (uint16_t)(((uint16_t)data[6] << 8) | data[7]);
    ocw_rbuf_init(payload, data + OCW_HEADER_SIZE, (size_t)length - 4u);
    return OCW_OK;
}

/* A decode is well-formed only if it consumed the payload exactly with no
 * underflow — trailing bytes mean the frame doesn't match this v1 layout. */
static ocw_result r_done(const ocw_rbuf *r) {
    if (r->underflow) return OCW_E_MALFORMED;
    if (r->pos != r->len) return OCW_E_MALFORMED;
    return OCW_OK;
}

/* --- Version negotiation (PROTOCOL.md §3.2) ----------------------------- */

ocw_result ocw_negotiate_version(uint16_t client_min, uint16_t client_max,
                               uint16_t server_min, uint16_t server_max,
                               uint16_t *chosen, uint16_t *reject_code) {
    if (client_max < server_min) { *reject_code = OCW_ERR_VERSION_TOO_OLD; return OCW_E_MALFORMED; }
    if (client_min > server_max) { *reject_code = OCW_ERR_VERSION_TOO_NEW; return OCW_E_MALFORMED; }
    *chosen = (server_max < client_max) ? server_max : client_max;
    return OCW_OK;
}

/* --- Encoders ----------------------------------------------------------- */

/* Reject a body that exceeds the message-body cap before doing any writing. */
#define CHECK_BODY(slice) do { if ((slice).len > OCW_MAX_BODY_SIZE) return OCW_E_BODY_TOO_LARGE; } while (0)

ocw_result ocw_encode_hello(ocw_wbuf *w, const ocw_hello *m) {
    size_t off = frame_begin(w, OCW_HANDSHAKE_VERSION, OCW_MSG_HELLO);
    ocw_w_u16(w, m->min_version);
    ocw_w_u16(w, m->max_version);
    ocw_w_str(w, m->client_info);
    return frame_end(w, off);
}

ocw_result ocw_encode_welcome(ocw_wbuf *w, const ocw_welcome *m) {
    size_t off = frame_begin(w, OCW_HANDSHAKE_VERSION, OCW_MSG_WELCOME);
    ocw_w_u16(w, m->chosen_version);
    ocw_w_u64(w, m->server_time);
    return frame_end(w, off);
}

ocw_result ocw_encode_reject(ocw_wbuf *w, const ocw_reject *m) {
    size_t off = frame_begin(w, OCW_HANDSHAKE_VERSION, OCW_MSG_REJECT);
    ocw_w_u16(w, m->code);
    ocw_w_str(w, m->message);
    return frame_end(w, off);
}

ocw_result ocw_encode_auth_challenge(ocw_wbuf *w, uint16_t version, const ocw_auth_challenge *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUTH_CHALLENGE);
    uint8_t n = m->n_sources > OCW_MAX_SOURCES ? OCW_MAX_SOURCES : m->n_sources;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) {
        ocw_w_str(w, m->sources[i].id);
        ocw_w_u8(w, m->sources[i].kind);
        ocw_w_str(w, m->sources[i].label);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_auth_begin(ocw_wbuf *w, uint16_t version, const ocw_auth_begin *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUTH_BEGIN);
    ocw_w_str(w, m->source);
    ocw_w_str(w, m->redirect_uri);
    ocw_w_str(w, m->challenge);
    return frame_end(w, off);
}

ocw_result ocw_encode_auth_redirect(ocw_wbuf *w, uint16_t version, const ocw_auth_redirect *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUTH_REDIRECT);
    ocw_w_str(w, m->authorize_url);
    return frame_end(w, off);
}

ocw_result ocw_encode_auth_device_begin(ocw_wbuf *w, uint16_t version, const ocw_auth_device_begin *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUTH_DEVICE_BEGIN);
    ocw_w_str(w, m->source);
    ocw_w_str(w, m->challenge);
    return frame_end(w, off);
}

ocw_result ocw_encode_auth_device(ocw_wbuf *w, uint16_t version, const ocw_auth_device *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUTH_DEVICE);
    ocw_w_str(w, m->device_code);
    ocw_w_str(w, m->user_code);
    ocw_w_str(w, m->verification_path);
    ocw_w_u16(w, m->interval_s);
    ocw_w_u16(w, m->expires_in_s);
    return frame_end(w, off);
}

ocw_result ocw_encode_auth_device_poll(ocw_wbuf *w, uint16_t version, const ocw_auth_device_poll *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUTH_DEVICE_POLL);
    ocw_w_str(w, m->device_code);
    return frame_end(w, off);
}

ocw_result ocw_encode_auth_device_token(ocw_wbuf *w, uint16_t version, const ocw_auth_device_token *m) {
    CHECK_BODY(m->token);
    size_t off = frame_begin(w, version, OCW_MSG_AUTH_DEVICE_TOKEN);
    ocw_w_lstr(w, m->token);
    return frame_end(w, off);
}

ocw_result ocw_encode_auth_continue(ocw_wbuf *w, uint16_t version, const ocw_auth_continue *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUTH_CONTINUE);
    ocw_w_u8(w, m->step);
    return frame_end(w, off);
}

ocw_result ocw_encode_auth(ocw_wbuf *w, uint16_t version, const ocw_auth *m) {
    CHECK_BODY(m->credential);
    size_t off = frame_begin(w, version, OCW_MSG_AUTH);
    ocw_w_u8(w, m->method);
    ocw_w_str(w, m->source);
    ocw_w_lstr(w, m->credential);
    ocw_w_str(w, m->proof);
    ocw_w_str(w, m->state);
    return frame_end(w, off);
}

ocw_result ocw_encode_auth_ok(ocw_wbuf *w, uint16_t version, const ocw_auth_ok *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUTH_OK);
    ocw_w_u64(w, m->user_id);
    ocw_w_u8(w, m->role);
    ocw_w_u64(w, m->session_expiry);
    ocw_w_bytes(w, m->session_token);
    return frame_end(w, off);
}

ocw_result ocw_encode_workspace_info(ocw_wbuf *w, uint16_t version, const ocw_workspace_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_WORKSPACE_INFO);
    ocw_w_u8(w, m->deployment_mode);
    ocw_w_u32(w, m->max_users);
    ocw_w_str(w, m->workspace_name);        /* u16 length + bytes */
    ocw_w_u8(w, m->call_max);
    ocw_w_u8(w, m->mode);
    ocw_w_u64(w, m->max_video_size);
    ocw_w_str(w, m->audience);
    return frame_end(w, off);
}

ocw_result ocw_encode_workspace_address(ocw_wbuf *w, uint16_t version, const ocw_workspace_address *m) {
    size_t off = frame_begin(w, version, OCW_MSG_WORKSPACE_ADDRESS);
    ocw_w_str(w, m->address);
    return frame_end(w, off);
}

ocw_result ocw_encode_server_build(ocw_wbuf *w, uint16_t version, const ocw_server_build *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SERVER_BUILD);
    ocw_w_str(w, m->build);
    return frame_end(w, off);
}

ocw_result ocw_encode_logout(ocw_wbuf *w, uint16_t version, const ocw_logout *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LOGOUT);
    ocw_w_u8(w, m->scope);
    ocw_w_bytes(w, m->session_token);
    return frame_end(w, off);
}

ocw_result ocw_encode_send(ocw_wbuf *w, uint16_t version, const ocw_send *m) {
    CHECK_BODY(m->body);
    size_t off = frame_begin(w, version, OCW_MSG_SEND);
    ocw_w_u64(w, m->channel_id);
    ocw_w_idem(w, m->idem);
    ocw_w_lstr(w, m->body);
    /* Forward source (REQ-057); 0/0 when this is an ordinary message. */
    ocw_w_u64(w, m->src_channel);
    ocw_w_u64(w, m->src_message);
    /* Optional trailing attachment-id list (REQ-140): written only when present,
     * so a message with no attachments matches the original layout exactly. */
    if (m->n_attach) {
        uint16_t n = m->n_attach > OCW_MAX_ATTACH ? OCW_MAX_ATTACH : m->n_attach;
        ocw_w_u16(w, n);
        for (uint16_t i = 0; i < n; i++) ocw_w_u64(w, m->attach_ids[i]);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_send_ack(ocw_wbuf *w, uint16_t version, const ocw_send_ack *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SEND_ACK);
    ocw_w_idem(w, m->idem);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->server_time);
    return frame_end(w, off);
}

/* One attachment entry, as every message frame carries it (REQ-140/165). The
 * media fields follow only for a video message, so an ordinary file costs one
 * byte more than it did before video messages. */
int ocw_mime_is_image(ocw_slice mime) {
    return mime.len >= 6 && mime.ptr && memcmp(mime.ptr, "image/", 6) == 0;
}

static void w_attach_entry(ocw_wbuf *w, const ocw_attach_entry *a) {
    ocw_w_u64(w, a->id);
    ocw_w_str(w, a->filename);
    ocw_w_str(w, a->mime);
    ocw_w_u64(w, a->size);
    ocw_w_u8(w, a->reclaimed);
    ocw_w_u8(w, a->media_kind);
    if (a->media_kind == OCW_MEDIA_VIDEO_MESSAGE) {
        ocw_w_u32(w, a->duration_ms);
        ocw_w_u16(w, a->width);
        ocw_w_u16(w, a->height);
        ocw_w_u64(w, a->poster_id);
        ocw_w_u64(w, a->transcript_id);
    } else if (a->media_kind == OCW_MEDIA_SNIPPET) {
        ocw_w_str(w, a->title);
        ocw_w_str(w, a->language);
        ocw_w_u64(w, a->edited_at_ms);
    } else if (a->media_kind == OCW_MEDIA_AUDIO_CLIP) {
        ocw_w_u32(w, a->duration_ms);
    }
    if (ocw_mime_is_image(a->mime)) ocw_w_str(w, a->alt);   /* an image's description (60) */
}

static ocw_result r_attach_entry(ocw_rbuf *p, ocw_attach_entry *a) {
    a->id = ocw_r_u64(p);
    a->filename = ocw_r_str(p);
    a->mime = ocw_r_str(p);
    a->size = ocw_r_u64(p);
    a->reclaimed = ocw_r_u8(p);
    a->media_kind = ocw_r_u8(p);
    a->duration_ms = 0; a->width = a->height = 0; a->poster_id = 0; a->transcript_id = 0;
    a->title.ptr = a->language.ptr = NULL; a->title.len = a->language.len = 0;
    a->edited_at_ms = 0;
    if (a->media_kind == OCW_MEDIA_VIDEO_MESSAGE) {
        a->duration_ms = ocw_r_u32(p);
        a->width = ocw_r_u16(p);
        a->height = ocw_r_u16(p);
        a->poster_id = ocw_r_u64(p);
        a->transcript_id = ocw_r_u64(p);
    } else if (a->media_kind == OCW_MEDIA_SNIPPET) {
        a->title = ocw_r_str(p);
        a->language = ocw_r_str(p);
        a->edited_at_ms = ocw_r_u64(p);
        if (a->title.len > OCW_SNIPPET_TITLE_MAX || a->language.len > OCW_SNIPPET_LANG_MAX) return OCW_E_MALFORMED;
    } else if (a->media_kind == OCW_MEDIA_AUDIO_CLIP) {
        a->duration_ms = ocw_r_u32(p);
    } else if (a->media_kind != OCW_MEDIA_NONE) {
        return OCW_E_MALFORMED;               /* a kind this version does not define */
    }
    a->alt.ptr = NULL; a->alt.len = 0;
    if (ocw_mime_is_image(a->mime)) {
        a->alt = ocw_r_str(p);
        if (a->alt.len > OCW_ALT_TEXT_MAX) return OCW_E_MALFORMED;
    }
    return OCW_OK;
}

ocw_result ocw_encode_edit_snippet(ocw_wbuf *w, uint16_t version, const ocw_edit_snippet *m) {
    size_t off = frame_begin(w, version, OCW_MSG_EDIT_SNIPPET);
    ocw_w_u64(w, m->message_id); ocw_w_u64(w, m->attachment_id); ocw_w_u64(w, m->new_attachment_id);
    return frame_end(w, off);
}
ocw_result ocw_decode_edit_snippet(ocw_rbuf *p, ocw_edit_snippet *m) {
    m->message_id = ocw_r_u64(p); m->attachment_id = ocw_r_u64(p); m->new_attachment_id = ocw_r_u64(p);
    return r_done(p);
}
ocw_result ocw_encode_snippet_edited(ocw_wbuf *w, uint16_t version, const ocw_snippet_edited *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SNIPPET_EDITED);
    ocw_w_u64(w, m->message_id); ocw_w_u64(w, m->channel_id); ocw_w_u64(w, m->attachment_id);
    w_attach_entry(w, &m->entry);
    return frame_end(w, off);
}
ocw_result ocw_decode_snippet_edited(ocw_rbuf *p, ocw_snippet_edited *m) {
    m->message_id = ocw_r_u64(p); m->channel_id = ocw_r_u64(p); m->attachment_id = ocw_r_u64(p);
    if (r_attach_entry(p, &m->entry) != OCW_OK) return OCW_E_MALFORMED;
    return r_done(p);
}

static ocw_result encode_broadcast_as(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_broadcast *m);
ocw_result ocw_encode_broadcast(ocw_wbuf *w, uint16_t version, const ocw_broadcast *m) {
    return encode_broadcast_as(w, version, OCW_MSG_BROADCAST, m);
}
ocw_result ocw_encode_msg_restored(ocw_wbuf *w, uint16_t version, const ocw_broadcast *m) {
    return encode_broadcast_as(w, version, OCW_MSG_MSG_RESTORED, m);
}
static ocw_result encode_broadcast_as(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_broadcast *m) {
    CHECK_BODY(m->body);
    size_t off = frame_begin(w, version, type);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->author_id);
    ocw_w_u64(w, m->server_time);
    ocw_w_u8(w, m->kind);
    ocw_w_u8(w, m->broadcast_stored ? 1u : 0u);
    ocw_w_u64(w, m->parent_id);               /* a reply also in the channel (REQ-062), else 0 */
    ocw_w_u64(w, m->call_id);                 /* a call message's call (CALLS.md §1), else 0 */
    ocw_w_str(w, m->via);                     /* the AI client it came through (AUTH.md §8.13), else empty */
    ocw_w_str(w, m->author_icon);             /* the icon an app posted it under, else empty */
    ocw_w_lstr(w, m->body);
    /* Optional trailing block (REQ-140/170): the attachment list, then an
     * optional author-name override. Both are self-describing — present only
     * when non-empty — but because two optional fields share the tail, an
     * author name with no attachments still writes a zero attachment count so
     * the decoder knows a name follows. Absent entirely -> byte-identical to the
     * original layout. */
    if (m->n_attach || m->author_name.len) {
        uint16_t n = m->n_attach > OCW_MAX_ATTACH ? OCW_MAX_ATTACH : m->n_attach;
        ocw_w_u16(w, n);
        for (uint16_t i = 0; i < n; i++) {
            w_attach_entry(w, &m->attach[i]);
        }
        if (m->author_name.len) ocw_w_str(w, m->author_name);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_client_ack(ocw_wbuf *w, uint16_t version, const ocw_client_ack *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CLIENT_ACK);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_read_cursor(ocw_wbuf *w, uint16_t version, const ocw_read_cursor *m) {
    size_t off = frame_begin(w, version, OCW_MSG_READ_CURSOR);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->user_id);
    ocw_w_u64(w, m->message_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_edit(ocw_wbuf *w, uint16_t version, const ocw_edit *m) {
    CHECK_BODY(m->body);
    size_t off = frame_begin(w, version, OCW_MSG_EDIT);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_lstr(w, m->body);
    return frame_end(w, off);
}

ocw_result ocw_encode_delete(ocw_wbuf *w, uint16_t version, const ocw_delete *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DELETE);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_msg_edited(ocw_wbuf *w, uint16_t version, const ocw_msg_edited *m) {
    CHECK_BODY(m->body);
    size_t off = frame_begin(w, version, OCW_MSG_MSG_EDITED);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->author_id);
    ocw_w_u64(w, m->edited_at);
    ocw_w_lstr(w, m->body);
    return frame_end(w, off);
}

ocw_result ocw_encode_msg_deleted(ocw_wbuf *w, uint16_t version, const ocw_msg_deleted *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MSG_DELETED);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->author_id);
    ocw_w_u64(w, m->deleted_by);
    ocw_w_u64(w, m->deleted_at);
    return frame_end(w, off);
}

ocw_result ocw_encode_react(ocw_wbuf *w, uint16_t version, const ocw_react *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REACT);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_str(w, m->emoji);
    ocw_w_u8(w, m->op);
    return frame_end(w, off);
}

ocw_result ocw_encode_reaction_updated(ocw_wbuf *w, uint16_t version, const ocw_reaction_updated *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REACTION_UPDATED);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->user_id);
    ocw_w_str(w, m->emoji);
    ocw_w_u8(w, m->op);
    ocw_w_u64(w, m->count);
    return frame_end(w, off);
}

ocw_result ocw_encode_move_message(ocw_wbuf *w, uint16_t version, const ocw_move_message *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MOVE_MESSAGE);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->dest_channel_id);
    ocw_w_u64(w, m->dest_parent_id);
    ocw_w_u8(w, m->leave_marker ? 1u : 0u);
    return frame_end(w, off);
}

ocw_result ocw_decode_move_message(ocw_rbuf *p, ocw_move_message *m) {
    m->message_id = ocw_r_u64(p);
    m->dest_channel_id = ocw_r_u64(p);
    m->dest_parent_id = ocw_r_u64(p);
    m->leave_marker = ocw_r_u8(p);
    if (m->leave_marker > 1) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_message_moved(ocw_wbuf *w, uint16_t version, const ocw_message_moved *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MESSAGE_MOVED);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->from_channel);
    ocw_w_u64(w, m->to_channel);
    ocw_w_u64(w, m->to_parent);
    ocw_w_u32(w, m->count);
    return frame_end(w, off);
}

ocw_result ocw_decode_message_moved(ocw_rbuf *p, ocw_message_moved *m) {
    m->message_id = ocw_r_u64(p);
    m->from_channel = ocw_r_u64(p);
    m->to_channel = ocw_r_u64(p);
    m->to_parent = ocw_r_u64(p);
    m->count = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_encode_pin(ocw_wbuf *w, uint16_t version, const ocw_pin *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PIN);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u8(w, m->op);
    return frame_end(w, off);
}

ocw_result ocw_encode_pin_updated(ocw_wbuf *w, uint16_t version, const ocw_pin_updated *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PIN_UPDATED);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->user_id);
    ocw_w_u8(w, m->op);
    ocw_w_u64(w, m->pinned_at);
    return frame_end(w, off);
}

ocw_result ocw_encode_unfurl(ocw_wbuf *w, uint16_t version, const ocw_unfurl *m) {
    size_t off = frame_begin(w, version, OCW_MSG_UNFURL);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_str(w, m->url);
    ocw_w_str(w, m->title);
    ocw_w_str(w, m->descr);
    return frame_end(w, off);
}

ocw_result ocw_encode_attach_media_set(ocw_wbuf *w, uint16_t version, const ocw_attach_media_set *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ATTACH_MEDIA_SET);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u8(w, m->media_kind);
    if (m->media_kind == OCW_MEDIA_SNIPPET) {
        ocw_w_str(w, m->title);
        ocw_w_str(w, m->language);
        ocw_w_str(w, m->text);
        return frame_end(w, off);
    }
    if (m->media_kind == OCW_MEDIA_AUDIO_CLIP) {
        ocw_w_u32(w, m->duration_ms);
        return frame_end(w, off);
    }
    ocw_w_u32(w, m->duration_ms);
    ocw_w_u16(w, m->width);
    ocw_w_u16(w, m->height);
    ocw_w_u64(w, m->poster_id);
    ocw_w_u64(w, m->transcript_id);
    ocw_w_str(w, m->transcript);
    return frame_end(w, off);
}

ocw_result ocw_encode_attach_media_ok(ocw_wbuf *w, uint16_t version, const ocw_attach_media_ok *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ATTACH_MEDIA_OK);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_forward(ocw_wbuf *w, uint16_t version, const ocw_forward *m) {
    size_t off = frame_begin(w, version, OCW_MSG_FORWARD);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->src_channel);
    ocw_w_u64(w, m->src_message);
    ocw_w_u64(w, m->src_author);
    ocw_w_str(w, m->src_excerpt);
    ocw_w_u16(w, m->n_attach);
    ocw_w_str(w, m->src_attach_name);
    ocw_w_u8(w, m->src_action);
    return frame_end(w, off);
}

ocw_result ocw_encode_action(ocw_wbuf *w, uint16_t version, const ocw_action *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ACTION);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->actor_id);
    ocw_w_str(w, m->actor_name);
    ocw_w_u32(w, m->text_start);
    ocw_w_u32(w, m->text_len);
    return frame_end(w, off);
}

/* Polls (REQ-225). Option lists are a u8 count; a count past
 * OCW_POLL_MAX_OPTIONS is clamped on the way out and refused on the way in. */
ocw_result ocw_encode_post_poll(ocw_wbuf *w, uint16_t version, const ocw_post_poll *m) {
    CHECK_BODY(m->question);
    size_t off = frame_begin(w, version, OCW_MSG_POST_POLL);
    ocw_w_u64(w, m->channel_id);
    ocw_w_idem(w, m->idem);
    ocw_w_u64(w, m->parent_id);
    ocw_w_lstr(w, m->question);
    ocw_w_u8(w, m->flags);
    ocw_w_u64(w, m->close_at_ms);
    uint8_t n = m->n_options > OCW_POLL_MAX_OPTIONS ? (uint8_t)OCW_POLL_MAX_OPTIONS : m->n_options;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) ocw_w_str(w, m->options[i]);
    return frame_end(w, off);
}

ocw_result ocw_encode_vote(ocw_wbuf *w, uint16_t version, const ocw_vote *m) {
    size_t off = frame_begin(w, version, OCW_MSG_VOTE);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    uint8_t n = m->count > OCW_POLL_MAX_OPTIONS ? (uint8_t)OCW_POLL_MAX_OPTIONS : m->count;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) ocw_w_u8(w, m->picks[i]);
    return frame_end(w, off);
}

ocw_result ocw_encode_poll(ocw_wbuf *w, uint16_t version, const ocw_poll_msg *m) {
    size_t off = frame_begin(w, version, OCW_MSG_POLL);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->flags);
    ocw_w_u64(w, m->close_at_ms);
    ocw_w_u32(w, m->voters);
    ocw_w_u16(w, m->mine);
    uint8_t n = m->n_options > OCW_POLL_MAX_OPTIONS ? (uint8_t)OCW_POLL_MAX_OPTIONS : m->n_options;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) {
        ocw_w_str(w, m->options[i].label);
        ocw_w_u32(w, m->options[i].count);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_edit_poll(ocw_wbuf *w, uint16_t version, const ocw_edit_poll *m) {
    size_t off = frame_begin(w, version, OCW_MSG_EDIT_POLL);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u8(w, m->flags);
    ocw_w_u64(w, m->close_at_ms);
    uint8_t n = m->n_options > OCW_POLL_MAX_OPTIONS ? (uint8_t)OCW_POLL_MAX_OPTIONS : m->n_options;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) ocw_w_str(w, m->options[i]);
    return frame_end(w, off);
}

ocw_result ocw_encode_todo_add(ocw_wbuf *w, uint16_t version, const ocw_todo_add *m) {
    size_t off = frame_begin(w, version, OCW_MSG_TODO_ADD);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_str(w, m->name);
    ocw_w_str(w, m->description);
    return frame_end(w, off);
}

ocw_result ocw_encode_todo_mark(ocw_wbuf *w, uint16_t version, const ocw_todo_mark *m) {
    size_t off = frame_begin(w, version, OCW_MSG_TODO_MARK);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u16(w, m->task);
    ocw_w_u8(w, m->done ? 1u : 0u);
    return frame_end(w, off);
}

ocw_result ocw_encode_todo_rename(ocw_wbuf *w, uint16_t version, const ocw_todo_rename *m) {
    size_t off = frame_begin(w, version, OCW_MSG_TODO_RENAME);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_str(w, m->title);
    return frame_end(w, off);
}

ocw_result ocw_encode_todo(ocw_wbuf *w, uint16_t version, const ocw_todo_msg *m) {
    if (m->n > OCW_TODO_CHUNK || m->total > OCW_TODO_MAX_TASKS || (uint32_t)m->first + m->n > m->total)
        return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_TODO);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->author_id);
    ocw_w_str(w, m->title);
    ocw_w_u16(w, m->total);
    ocw_w_u16(w, m->first);
    ocw_w_u8(w, m->n);
    for (uint8_t i = 0; i < m->n; i++) {
        const ocw_todo_task *t = &m->tasks[i];
        ocw_w_str(w, t->name);
        ocw_w_str(w, t->description);
        ocw_w_u8(w, t->done ? 1u : 0u);
        ocw_w_u64(w, t->done_by);
        ocw_w_u64(w, t->done_at_ms);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_list_poll_voters(ocw_wbuf *w, uint16_t version, const ocw_list_poll_voters *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_POLL_VOTERS);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_poll_voters(ocw_wbuf *w, uint16_t version, uint64_t message_id,
                                const ocw_poll_voter *voters, uint16_t count) {
    size_t off = frame_begin(w, version, OCW_MSG_POLL_VOTERS);
    ocw_w_u64(w, message_id);
    ocw_w_u16(w, count);
    for (uint16_t i = 0; i < count; i++) {
        ocw_w_u8(w, voters[i].option);
        ocw_w_u64(w, voters[i].user_id);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_summarize(ocw_wbuf *w, uint16_t version, const ocw_summarize *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SUMMARIZE);
    ocw_w_u32(w, m->req_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->scope);
    ocw_w_u64(w, m->start_ms);
    ocw_w_u64(w, m->end_ms);
    ocw_w_u64(w, m->thread_root);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_summary(ocw_wbuf *w, uint16_t version, const ocw_summary *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SUMMARY);
    ocw_w_u32(w, m->req_id);
    ocw_w_u8(w, m->status);
    ocw_w_u64(w, m->summary_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->start_ms);
    ocw_w_u64(w, m->end_ms);
    ocw_w_str(w, m->version);
    ocw_w_lstr(w, m->body);
    return frame_end(w, off);
}

ocw_result ocw_encode_recap(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_recap *m) {
    if (m->count > OCW_RECAP_MAX || m->time_min > 1439 || (m->days & 0x80u) ||
        (type != OCW_MSG_RECAP_SET && type != OCW_MSG_RECAP)) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, type);
    ocw_w_u16(w, m->time_min);
    ocw_w_u8(w, m->days);
    ocw_w_u16(w, (uint16_t)m->tz_offset_min);
    ocw_w_u8(w, m->count);
    for (uint8_t i = 0; i < m->count; i++) ocw_w_u64(w, m->channels[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_recap(ocw_rbuf *p, ocw_recap *m) {
    memset(m, 0, sizeof *m);
    m->time_min = ocw_r_u16(p);
    m->days = ocw_r_u8(p);
    m->tz_offset_min = (int16_t)ocw_r_u16(p);
    m->count = ocw_r_u8(p);
    if (m->count > OCW_RECAP_MAX || m->time_min > 1439 || (m->days & 0x80u)) return OCW_E_MALFORMED;
    for (uint8_t i = 0; i < m->count; i++) m->channels[i] = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_summary_queued(ocw_wbuf *w, uint16_t version, const ocw_summary_queued *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SUMMARY_QUEUED);
    ocw_w_u32(w, m->req_id);
    ocw_w_u16(w, m->position);
    return frame_end(w, off);
}

/* DETACH and CANCEL share the one field. */
ocw_result ocw_encode_summary_req(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_summary_req *m) {
    size_t off = frame_begin(w, version, type);
    ocw_w_u32(w, m->req_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_summary_ready(ocw_wbuf *w, uint16_t version, const ocw_summary_ready *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SUMMARY_READY);
    ocw_w_u64(w, m->notice_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->scope);
    ocw_w_u8(w, m->status);
    ocw_w_u64(w, m->start_ms);
    ocw_w_u64(w, m->end_ms);
    ocw_w_u64(w, m->made_at_ms);
    return frame_end(w, off);
}

ocw_result ocw_encode_summary_open(ocw_wbuf *w, uint16_t version, const ocw_summary_open *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SUMMARY_OPEN);
    ocw_w_u32(w, m->req_id);
    ocw_w_u64(w, m->notice_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_summary_dismiss(ocw_wbuf *w, uint16_t version, const ocw_summary_dismiss *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SUMMARY_DISMISS);
    ocw_w_u64(w, m->notice_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_pins(ocw_wbuf *w, uint16_t version, const ocw_list_pins *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_PINS);
    ocw_w_u64(w, m->channel_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_pinned_msg(ocw_wbuf *w, uint16_t version, const ocw_pinned_msg *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PINNED_MSG);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->author_id);
    ocw_w_u64(w, m->server_time);
    ocw_w_u64(w, m->pinned_by);
    ocw_w_u64(w, m->pinned_at);
    ocw_w_str(w, m->body);
    ocw_w_str(w, m->attach_name);
    ocw_w_u8(w, m->action);
    return frame_end(w, off);
}

ocw_result ocw_encode_pins(ocw_wbuf *w, uint16_t version, const ocw_pins *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PINS);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u32(w, m->count);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_members(ocw_wbuf *w, uint16_t version, const ocw_list_members *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_MEMBERS);
    ocw_w_u64(w, m->channel_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_member_entry(ocw_wbuf *w, uint16_t version, const ocw_member_entry *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MEMBER_ENTRY);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->user_id);
    ocw_w_u8(w, m->role);
    ocw_w_u64(w, m->joined_at);
    return frame_end(w, off);
}

ocw_result ocw_encode_mention_unresolved(ocw_wbuf *w, uint16_t version, const ocw_mention_unresolved *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MENTION_UNRESOLVED);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u8(w, m->can_add);
    ocw_w_u8(w, m->is_private);
    uint16_t n = m->count > OCW_UNRESOLVED_MAX ? OCW_UNRESOLVED_MAX : m->count;
    ocw_w_u16(w, n);
    for (uint16_t i = 0; i < n; i++) {
        ocw_w_u64(w, m->who[i].user_id);
        ocw_w_str(w, ocw_slice_str(m->who[i].name));
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_members(ocw_wbuf *w, uint16_t version, const ocw_members *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MEMBERS);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u32(w, m->count);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_files(ocw_wbuf *w, uint16_t version, const ocw_list_files *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_FILES);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->before_ms);
    ocw_w_u64(w, m->before_id);
    ocw_w_str(w, m->name);
    ocw_w_u64(w, m->folder_id);
    ocw_w_u64(w, m->uploader_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_file_folders(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_FILE_FOLDERS);
    return frame_end(w, off);
}

ocw_result ocw_encode_set_file_folder(ocw_wbuf *w, uint16_t version, const ocw_set_file_folder *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_FILE_FOLDER);
    ocw_w_u8(w, m->op);
    ocw_w_u64(w, m->folder_id);
    ocw_w_str(w, m->name);
    ocw_w_u16(w, m->position);
    return frame_end(w, off);
}

ocw_result ocw_encode_file_folder_item(ocw_wbuf *w, uint16_t version, const ocw_file_folder_item *m) {
    size_t off = frame_begin(w, version, OCW_MSG_FILE_FOLDER_ITEM);
    ocw_w_u8(w, m->op);
    ocw_w_u64(w, m->folder_id);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_file_folders(ocw_wbuf *w, uint16_t version, const ocw_file_folders *m) {
    if (m->n > OCW_MAX_FOLDER_ROWS || m->n_starred > OCW_MAX_FOLDER_FILES) return OCW_E_TOO_LARGE;
    size_t off = frame_begin(w, version, OCW_MSG_FILE_FOLDERS);
    ocw_w_u16(w, m->n);
    for (uint16_t i = 0; i < m->n; i++) {
        ocw_w_u64(w, m->entries[i].folder_id);
        ocw_w_str(w, m->entries[i].name);
        ocw_w_u16(w, m->entries[i].position);
        ocw_w_u16(w, m->entries[i].count);
        ocw_w_u8 (w, m->entries[i].kind);
    }
    ocw_w_u16(w, m->n_starred);
    for (uint16_t i = 0; i < m->n_starred; i++) ocw_w_u64(w, m->starred[i]);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_channel_feeds(ocw_wbuf *w, uint16_t version, const ocw_list_channel_feeds *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_CHANNEL_FEEDS);
    ocw_w_u64(w, m->channel_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_set_channel_feed(ocw_wbuf *w, uint16_t version, const ocw_set_channel_feed *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_CHANNEL_FEED);
    ocw_w_u8(w, m->op);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->feed_id);
    ocw_w_str(w, m->url);
    return frame_end(w, off);
}

ocw_result ocw_encode_channel_feeds(ocw_wbuf *w, uint16_t version, const ocw_channel_feeds *m) {
    if (m->n > OCW_MAX_CHANNEL_FEEDS) return OCW_E_TOO_LARGE;
    size_t off = frame_begin(w, version, OCW_MSG_CHANNEL_FEEDS);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u16(w, m->n);
    for (uint16_t i = 0; i < m->n; i++) {
        ocw_w_u64(w, m->entries[i].feed_id);
        ocw_w_str(w, m->entries[i].url);
        ocw_w_str(w, m->entries[i].title);
        ocw_w_u64(w, m->entries[i].added_by);
        ocw_w_u8(w, m->entries[i].paused);
        ocw_w_u64(w, m->entries[i].last_ok_ms);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_invitee_joined(ocw_wbuf *w, uint16_t version, const ocw_invitee_joined *m) {
    size_t off = frame_begin(w, version, OCW_MSG_INVITEE_JOINED);
    ocw_w_u64(w, m->user_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_get_sidebar_suggestions(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_GET_SIDEBAR_SUGGESTIONS);
    return frame_end(w, off);
}

ocw_result ocw_encode_sidebar_suggestions(ocw_wbuf *w, uint16_t version, const ocw_sidebar_suggestions *m) {
    if (m->n > OCW_MAX_SUGGESTIONS) return OCW_E_TOO_LARGE;
    size_t off = frame_begin(w, version, OCW_MSG_SIDEBAR_SUGGESTIONS);
    ocw_w_u8(w, m->n);
    for (uint8_t i = 0; i < m->n; i++) {
        if (m->items[i].n > OCW_MAX_SUGGEST_CHANNELS) return OCW_E_TOO_LARGE;
        ocw_w_u8(w, m->items[i].kind);
        ocw_w_u16(w, m->items[i].n);
        for (uint16_t k = 0; k < m->items[i].n; k++) ocw_w_u64(w, m->items[i].ids[k]);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_file_access(ocw_wbuf *w, uint16_t version, const ocw_file_access *m) {
    size_t off = frame_begin(w, version, OCW_MSG_FILE_ACCESS);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_file_access_info(ocw_wbuf *w, uint16_t version, const ocw_file_access_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_FILE_ACCESS_INFO);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->kind);
    ocw_w_str(w, m->name);
    ocw_w_u32(w, m->members);
    return frame_end(w, off);
}

ocw_result ocw_encode_file_entry(ocw_wbuf *w, uint16_t version, const ocw_file_entry *m) {
    size_t off = frame_begin(w, version, OCW_MSG_FILE_ENTRY);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->uploader_id);
    ocw_w_u64(w, m->size);
    ocw_w_u64(w, m->created_at);
    ocw_w_u8(w, m->reclaimed);
    ocw_w_str(w, m->filename);
    ocw_w_str(w, m->mime);
    ocw_w_u8(w, m->media_kind);
    ocw_w_u32(w, m->duration_ms);
    return frame_end(w, off);
}

ocw_result ocw_encode_files(ocw_wbuf *w, uint16_t version, const ocw_files *m) {
    size_t off = frame_begin(w, version, OCW_MSG_FILES);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u32(w, m->count);
    ocw_w_u8(w, m->more);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_reactions(ocw_wbuf *w, uint16_t version, const ocw_list_reactions *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_REACTIONS);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_reactions(ocw_wbuf *w, uint16_t version, const ocw_reactions *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REACTIONS);
    ocw_w_u64(w, m->message_id);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_str(w, m->entries[i].emoji);
        ocw_w_u64(w, m->entries[i].user_id);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_send_reply(ocw_wbuf *w, uint16_t version, const ocw_send_reply *m) {
    CHECK_BODY(m->body);
    size_t off = frame_begin(w, version, OCW_MSG_SEND_REPLY);
    ocw_w_u64(w, m->channel_id);
    ocw_w_idem(w, m->idem);
    ocw_w_u64(w, m->parent_id);
    ocw_w_u8(w, m->also_channel ? 1u : 0u);   /* also to the channel (REQ-062) */
    ocw_w_lstr(w, m->body);
    /* Optional trailing attachment-id list (REQ-140), as on SEND. */
    if (m->n_attach) {
        uint16_t n = m->n_attach > OCW_MAX_ATTACH ? OCW_MAX_ATTACH : m->n_attach;
        ocw_w_u16(w, n);
        for (uint16_t i = 0; i < n; i++) ocw_w_u64(w, m->attach_ids[i]);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_thread_reply(ocw_wbuf *w, uint16_t version, const ocw_thread_reply *m) {
    CHECK_BODY(m->body);
    size_t off = frame_begin(w, version, OCW_MSG_THREAD_REPLY);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->parent_id);
    ocw_w_u64(w, m->author_id);
    ocw_w_u64(w, m->server_time);
    ocw_w_u32(w, m->reply_count);
    /* Ahead of the body, so it stays in the fixed part: the tail below is
     * already optional, and a second field sharing it is how a decoder loses
     * its place. */
    ocw_w_u8(w, m->participant ? 1u : 0u);
    ocw_w_u8(w, m->broadcast_stored ? 1u : 0u);
    ocw_w_u8(w, m->also_channel ? 1u : 0u);
    ocw_w_u8(w, m->kind);
    ocw_w_u64(w, m->call_id);
    ocw_w_str(w, m->via);
    ocw_w_str(w, m->author_name);
    ocw_w_str(w, m->author_icon);
    ocw_w_lstr(w, m->body);
    /* Optional trailing attachment metadata (REQ-140), as on BROADCAST. */
    if (m->n_attach) {
        uint16_t n = m->n_attach > OCW_MAX_ATTACH ? OCW_MAX_ATTACH : m->n_attach;
        ocw_w_u16(w, n);
        for (uint16_t i = 0; i < n; i++) {
            w_attach_entry(w, &m->attach[i]);
        }
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_list_thread(ocw_wbuf *w, uint16_t version, const ocw_list_thread *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_THREAD);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->parent_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_thread(ocw_wbuf *w, uint16_t version, const ocw_thread *m) {
    size_t off = frame_begin(w, version, OCW_MSG_THREAD);
    ocw_w_u64(w, m->parent_id);
    ocw_w_u32(w, m->count);
    ocw_w_u8(w, m->truncated);   /* 1 if replies were capped */
    return frame_end(w, off);
}

ocw_result ocw_encode_thread_meta(ocw_wbuf *w, uint16_t version, const ocw_thread_meta *m) {
    size_t off = frame_begin(w, version, OCW_MSG_THREAD_META);
    ocw_w_u64(w, m->message_id);
    ocw_w_u32(w, m->reply_count);
    ocw_w_u64(w, m->last_reply_at);
    uint8_t n = m->n_repliers > OCW_THREAD_REPLIERS_MAX ? OCW_THREAD_REPLIERS_MAX : m->n_repliers;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) ocw_w_u64(w, m->repliers[i]);
    return frame_end(w, off);
}

ocw_result ocw_encode_create_channel(ocw_wbuf *w, uint16_t version, const ocw_create_channel *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CREATE_CHANNEL);
    ocw_w_str(w, m->name);
    ocw_w_u8(w, m->is_public);
    ocw_w_str(w, m->topic);
    ocw_w_str(w, m->description);
    return frame_end(w, off);
}

ocw_result ocw_encode_create_search_channel(ocw_wbuf *w, uint16_t version, const ocw_create_search_channel *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CREATE_SEARCH_CHANNEL);
    ocw_w_str(w, m->name);
    ocw_w_str(w, m->query);
    ocw_w_u8(w, m->scope);
    return frame_end(w, off);
}

ocw_result ocw_encode_set_search_query(ocw_wbuf *w, uint16_t version, const ocw_set_search_query *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_SEARCH_QUERY);
    ocw_w_u64(w, m->channel_id);
    ocw_w_str(w, m->query);
    return frame_end(w, off);
}

ocw_result ocw_encode_search_channel_info(ocw_wbuf *w, uint16_t version, const ocw_search_channel_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SEARCH_CHANNEL_INFO);
    ocw_w_u64(w, m->channel_id);
    ocw_w_str(w, m->query);
    ocw_w_u8(w, m->scope);
    ocw_w_u64(w, m->creator_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_create_search_channel(ocw_rbuf *p, ocw_create_search_channel *m) {
    m->name = ocw_r_str(p);
    m->query = ocw_r_str(p);
    m->scope = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_set_search_query(ocw_rbuf *p, ocw_set_search_query *m) {
    m->channel_id = ocw_r_u64(p);
    m->query = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_search_channel_info(ocw_rbuf *p, ocw_search_channel_info *m) {
    m->channel_id = ocw_r_u64(p);
    m->query = ocw_r_str(p);
    m->scope = ocw_r_u8(p);
    m->creator_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_update_channel(ocw_wbuf *w, uint16_t version, const ocw_update_channel *m) {
    size_t off = frame_begin(w, version, OCW_MSG_UPDATE_CHANNEL);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->op);
    ocw_w_str(w, m->value);
    return frame_end(w, off);
}

ocw_result ocw_encode_save_item(ocw_wbuf *w, uint16_t version, const ocw_save_item *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SAVE_ITEM);
    ocw_w_u64(w, m->message_id); ocw_w_u8(w, m->op); ocw_w_u64(w, m->remind_at_ms);
    return frame_end(w, off);
}
ocw_result ocw_encode_saved_updated(ocw_wbuf *w, uint16_t version, const ocw_saved_updated *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SAVED_UPDATED);
    ocw_w_u64(w, m->message_id); ocw_w_u8(w, m->op); ocw_w_u64(w, m->saved_at);
    ocw_w_u64(w, m->remind_at_ms);
    ocw_w_u64(w, m->done_at_ms);
    return frame_end(w, off);
}
ocw_result ocw_encode_list_saved(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_SAVED);
    return frame_end(w, off);
}
ocw_result ocw_encode_saved_msg(ocw_wbuf *w, uint16_t version, const ocw_saved_msg *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SAVED_MSG);
    ocw_w_u64(w, m->message_id); ocw_w_u64(w, m->channel_id); ocw_w_u64(w, m->author_id);
    ocw_w_u64(w, m->server_time); ocw_w_u64(w, m->saved_at);
    ocw_w_str(w, m->body); ocw_w_str(w, m->attach_name);
    ocw_w_u8(w, m->action);
    ocw_w_u64(w, m->remind_at_ms);
    ocw_w_u64(w, m->done_at_ms);
    return frame_end(w, off);
}
ocw_result ocw_encode_set_todo(ocw_wbuf *w, uint16_t version, const ocw_set_todo *m) {
    if (m->text.len > OCW_TODO_TEXT_MAX) return OCW_E_TOO_LARGE;
    size_t off = frame_begin(w, version, OCW_MSG_SET_TODO);
    ocw_w_u8(w, m->op); ocw_w_u64(w, m->id); ocw_w_str(w, m->text);
    ocw_w_u64(w, m->due_ms); ocw_w_u64(w, m->remind_at_ms);
    return frame_end(w, off);
}
ocw_result ocw_encode_todo_item(ocw_wbuf *w, uint16_t version, const ocw_todo_item *m) {
    if (m->text.len > OCW_TODO_TEXT_MAX) return OCW_E_TOO_LARGE;
    size_t off = frame_begin(w, version, OCW_MSG_TODO_ITEM);
    ocw_w_u64(w, m->id); ocw_w_str(w, m->text); ocw_w_u64(w, m->due_ms); ocw_w_u64(w, m->remind_at_ms);
    ocw_w_u64(w, m->done_at_ms); ocw_w_u64(w, m->created_at_ms); ocw_w_u8(w, m->deleted);
    return frame_end(w, off);
}
ocw_result ocw_encode_todos(ocw_wbuf *w, uint16_t version, uint32_t count) {
    size_t off = frame_begin(w, version, OCW_MSG_TODOS);
    ocw_w_u32(w, count);
    return frame_end(w, off);
}
ocw_result ocw_encode_saved(ocw_wbuf *w, uint16_t version, const ocw_saved *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SAVED);
    ocw_w_u32(w, m->count);
    return frame_end(w, off);
}

static ocw_result encode_collapsed(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_set_collapsed *m) {
    size_t off = frame_begin(w, version, type);
    ocw_w_u64(w, m->message_id);
    ocw_w_u8(w, m->on ? 1 : 0);
    return frame_end(w, off);
}
ocw_result ocw_encode_set_collapsed(ocw_wbuf *w, uint16_t version, const ocw_set_collapsed *m) {
    return encode_collapsed(w, version, OCW_MSG_SET_COLLAPSED, m);
}
ocw_result ocw_encode_collapsed_updated(ocw_wbuf *w, uint16_t version, const ocw_set_collapsed *m) {
    return encode_collapsed(w, version, OCW_MSG_COLLAPSED_UPDATED, m);
}
ocw_result ocw_encode_list_activity(ocw_wbuf *w, uint16_t version, uint8_t filter) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_ACTIVITY);
    ocw_w_u8(w, filter);
    return frame_end(w, off);
}

/* Tolerates the old empty body: a frame with nothing in it is the original
 * question, which is what every caller meant before there was a choice. */
ocw_result ocw_decode_list_activity(ocw_rbuf *p, uint8_t *filter) {
    uint8_t f = ocw_r_u8(p);
    if (p->underflow) { p->underflow = 0; f = OCW_ACTF_INVOLVED; }
    if (filter) *filter = f;
    return OCW_OK;
}
ocw_result ocw_encode_activity_entry(ocw_wbuf *w, uint16_t version, const ocw_activity_entry *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ACTIVITY_ENTRY);
    ocw_w_u8(w, m->kind); ocw_w_u64(w, m->message_id); ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->actor_id); ocw_w_u64(w, m->at); ocw_w_str(w, m->text);
    ocw_w_u8(w, m->action);
    return frame_end(w, off);
}
ocw_result ocw_encode_activity(ocw_wbuf *w, uint16_t version, const ocw_activity *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ACTIVITY);
    ocw_w_u32(w, m->count); ocw_w_u64(w, m->seen_at);
    return frame_end(w, off);
}

ocw_result ocw_encode_history_around(ocw_wbuf *w, uint16_t version, const ocw_history_around *m) {
    size_t off = frame_begin(w, version, OCW_MSG_HISTORY_AROUND);
    ocw_w_u64(w, m->channel_id); ocw_w_u64(w, m->message_id); ocw_w_u16(w, m->limit);
    return frame_end(w, off);
}

ocw_result ocw_encode_find_at_time(ocw_wbuf *w, uint16_t version, const ocw_find_at_time *m) {
    size_t off = frame_begin(w, version, OCW_MSG_FIND_AT_TIME);
    ocw_w_u64(w, m->channel_id); ocw_w_u64(w, m->parent_id); ocw_w_u64(w, m->at_ms);
    return frame_end(w, off);
}

ocw_result ocw_encode_found_at_time(ocw_wbuf *w, uint16_t version, const ocw_found_at_time *m) {
    size_t off = frame_begin(w, version, OCW_MSG_FOUND_AT_TIME);
    ocw_w_u64(w, m->channel_id); ocw_w_u64(w, m->parent_id);
    ocw_w_u64(w, m->message_id); ocw_w_u64(w, m->server_time);
    ocw_w_u8(w, m->exact ? 1u : 0u);
    return frame_end(w, off);
}

ocw_result ocw_encode_channel_info(ocw_wbuf *w, uint16_t version, const ocw_channel_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CHANNEL_INFO);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->kind);
    ocw_w_str(w, m->name);
    ocw_w_u8(w, m->is_public);
    ocw_w_u8(w, m->joined);
    ocw_w_u64(w, m->created_at);
    ocw_w_u64(w, m->peer_id);      /* 0 when not a DM; no longer optional (ARCH-93) */
    ocw_w_str(w, m->topic);
    ocw_w_u8(w, m->archived);
    /* A group DM's participants (REQ-056). Zero for everything else, so the field
     * costs two bytes on frames that do not need it. */
    {
        uint16_t np = m->n_peers > OCW_MAX_GROUP_DM + 1 ? (uint16_t)(OCW_MAX_GROUP_DM + 1) : m->n_peers;
        ocw_w_u16(w, np);
        for (uint16_t i = 0; i < np; i++) ocw_w_u64(w, m->peers[i]);
    }
    ocw_w_u8(w, m->e2e);
    ocw_w_u64(w, m->creator_id);
    {
        uint16_t nm = m->n_managers > OCW_MAX_CHANNEL_MANAGERS ? (uint16_t)OCW_MAX_CHANNEL_MANAGERS : m->n_managers;
        ocw_w_u16(w, nm);
        for (uint16_t i = 0; i < nm; i++) ocw_w_u64(w, m->managers[i]);
    }
    ocw_w_u8(w, m->post_policy);
    ocw_w_u8(w, m->call_policy);
    ocw_w_u8(w, m->hidden_tabs);
    return frame_end(w, off);
}

/* A channel's managers (REQ-036b): grant and revoke, one person each. */
ocw_result ocw_encode_channel_add_manager(ocw_wbuf *w, uint16_t version, const ocw_channel_member_op *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CHANNEL_ADD_MANAGER);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->user_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_channel_remove_manager(ocw_wbuf *w, uint16_t version, const ocw_channel_member_op *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CHANNEL_REMOVE_MANAGER);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->user_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_channel_manager_op(ocw_rbuf *p, ocw_channel_member_op *m) {
    m->channel_id = ocw_r_u64(p);
    m->user_id    = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_list_channels(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_CHANNELS);
    return frame_end(w, off);
}

ocw_result ocw_encode_deactivate_self(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_DEACTIVATE_SELF);
    return frame_end(w, off);
}

ocw_result ocw_encode_storage_status_req(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_STORAGE_STATUS_REQ);
    return frame_end(w, off);
}

ocw_result ocw_encode_channel_list(ocw_wbuf *w, uint16_t version, const ocw_channel_list *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CHANNEL_LIST);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->entries[i].channel_id);
        ocw_w_str(w, m->entries[i].name);
        ocw_w_u8(w, m->entries[i].is_public);
        ocw_w_u8(w, m->entries[i].joined);
        ocw_w_u8(w, m->entries[i].kind);
        ocw_w_u64(w, m->entries[i].last_message_at);
        ocw_w_u32(w, m->entries[i].unread);
        ocw_w_u64(w, m->entries[i].peer_id);
        ocw_w_str(w, m->entries[i].topic);
        ocw_w_u8(w, m->entries[i].archived);
        ocw_w_u64(w, m->entries[i].created_at);
        ocw_w_str(w, m->entries[i].preview);
        ocw_w_u64(w, m->entries[i].preview_author);
        ocw_w_u8(w, m->entries[i].preview_action);
        {
            uint16_t np = m->entries[i].n_peers > OCW_MAX_GROUP_DM + 1
                        ? (uint16_t)(OCW_MAX_GROUP_DM + 1) : m->entries[i].n_peers;
            ocw_w_u16(w, np);
            for (uint16_t k = 0; k < np; k++) ocw_w_u64(w, m->entries[i].peers[k]);
        }
        ocw_w_u8(w, m->entries[i].e2e);
        ocw_w_u64(w, m->entries[i].last_visit);
        ocw_w_u8(w, m->entries[i].may_leave);
        ocw_w_u8(w, m->entries[i].post_policy);
        ocw_w_u8(w, m->entries[i].closed);
        ocw_w_u8(w, m->entries[i].call_policy);
        ocw_w_u32(w, m->entries[i].member_count);
        ocw_w_u8(w, m->entries[i].hidden_tabs);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_open_dm(ocw_wbuf *w, uint16_t version, const ocw_open_dm *m) {
    size_t off = frame_begin(w, version, OCW_MSG_OPEN_DM);
    ocw_w_u64(w, m->user_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_create_webhook(ocw_wbuf *w, uint16_t version, const ocw_create_webhook *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CREATE_WEBHOOK);
    ocw_w_u64(w, m->channel_id);
    ocw_w_str(w, m->label);
    return frame_end(w, off);
}

ocw_result ocw_encode_webhook_info(ocw_wbuf *w, uint16_t version, const ocw_webhook_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_WEBHOOK_INFO);
    ocw_w_u64(w, m->webhook_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_bytes(w, m->token);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_webhooks(ocw_wbuf *w, uint16_t version, const ocw_list_webhooks *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_WEBHOOKS);
    ocw_w_u64(w, m->channel_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_webhook_list(ocw_wbuf *w, uint16_t version, const ocw_webhook_list *m) {
    size_t off = frame_begin(w, version, OCW_MSG_WEBHOOK_LIST);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->entries[i].webhook_id);
        ocw_w_u64(w, m->entries[i].channel_id);
        ocw_w_str(w, m->entries[i].label);
        ocw_w_u8(w, m->entries[i].disabled);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_delete_webhook(ocw_wbuf *w, uint16_t version, const ocw_delete_webhook *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DELETE_WEBHOOK);
    ocw_w_u64(w, m->webhook_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_webhook_deleted(ocw_wbuf *w, uint16_t version, const ocw_webhook_deleted *m) {
    size_t off = frame_begin(w, version, OCW_MSG_WEBHOOK_DELETED);
    ocw_w_u64(w, m->webhook_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_set_presence(ocw_wbuf *w, uint16_t version, const ocw_set_presence *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_PRESENCE);
    ocw_w_u8(w, m->status);
    return frame_end(w, off);
}

ocw_result ocw_encode_presence_update(ocw_wbuf *w, uint16_t version, const ocw_presence_update *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PRESENCE_UPDATE);
    ocw_w_u64(w, m->user_id);
    ocw_w_u8(w, m->status);
    ocw_w_u8(w, m->dnd);
    return frame_end(w, off);
}

ocw_result ocw_encode_set_tz_offset(ocw_wbuf *w, uint16_t version, const ocw_set_tz_offset *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_TZ_OFFSET);
    ocw_w_u16(w, (uint16_t)m->tz_offset_min);   /* two's complement; minutes east of UTC */
    return frame_end(w, off);
}

ocw_result ocw_encode_set_snooze(ocw_wbuf *w, uint16_t version, const ocw_set_snooze *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_SNOOZE);
    ocw_w_u32(w, m->minutes);
    return frame_end(w, off);
}

ocw_result ocw_encode_snooze(ocw_wbuf *w, uint16_t version, const ocw_snooze *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SNOOZE);
    ocw_w_u64(w, m->until_ms);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_tz_offset(ocw_rbuf *p, ocw_set_tz_offset *m) {
    m->tz_offset_min = (int16_t)ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_decode_set_snooze(ocw_rbuf *p, ocw_set_snooze *m) {
    m->minutes = ocw_r_u32(p);
    return r_done(p);
}

/* One encoder for both directions: the schedule a client sends and the schedule
 * the server echoes are the same fact, and two shapes for it would be two things
 * to keep in step (the argument DRAFT settled the same way). */
static ocw_result enc_schedule(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_schedule *m) {
    size_t off = frame_begin(w, version, type);
    ocw_w_u8(w, m->mode);
    ocw_w_u16(w, (uint16_t)m->tz_offset_min);   /* two's complement; minutes east of UTC */
    ocw_w_u16(w, m->start_min);
    ocw_w_u16(w, m->end_min);
    uint8_t n = m->count > OCW_SCHEDULE_DAYS ? (uint8_t)OCW_SCHEDULE_DAYS : m->count;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) {
        ocw_w_u8(w, m->days[i].weekday);
        ocw_w_u8(w, m->days[i].enabled);
        ocw_w_u16(w, m->days[i].start_min);
        ocw_w_u16(w, m->days[i].end_min);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_set_schedule(ocw_wbuf *w, uint16_t version, const ocw_schedule *m) {
    return enc_schedule(w, version, OCW_MSG_SET_SCHEDULE, m);
}

ocw_result ocw_encode_schedule(ocw_wbuf *w, uint16_t version, const ocw_schedule *m) {
    return enc_schedule(w, version, OCW_MSG_SCHEDULE, m);
}

ocw_result ocw_decode_schedule(ocw_rbuf *p, ocw_schedule *m, ocw_schedule_day *days) {
    m->mode = ocw_r_u8(p);
    m->tz_offset_min = (int16_t)ocw_r_u16(p);
    m->start_min = ocw_r_u16(p);
    m->end_min = ocw_r_u16(p);
    uint8_t n = ocw_r_u8(p);
    if (n > OCW_SCHEDULE_DAYS) return OCW_E_MALFORMED;
    for (uint8_t i = 0; i < n && !p->underflow; i++) {
        days[i].weekday = ocw_r_u8(p);
        days[i].enabled = ocw_r_u8(p);
        days[i].start_min = ocw_r_u16(p);
        days[i].end_min = ocw_r_u16(p);
    }
    m->count = n;
    m->days = days;
    return r_done(p);
}

ocw_result ocw_encode_set_keywords(ocw_wbuf *w, uint16_t version, const ocw_set_keywords *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_KEYWORDS);
    uint8_t n = m->count > OCW_MAX_KEYWORDS ? (uint8_t)OCW_MAX_KEYWORDS : m->count;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) ocw_w_str(w, m->terms[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_keywords(ocw_rbuf *p, ocw_slice *terms, uint8_t cap, uint8_t *out_n) {
    uint8_t n = ocw_r_u8(p);
    for (uint8_t i = 0; i < n && !p->underflow; i++) {
        ocw_slice t = ocw_r_str(p);
        if (i < cap) terms[i] = t;
    }
    *out_n = n > cap ? cap : n;
    return r_done(p);
}

ocw_result ocw_encode_set_priority(ocw_wbuf *w, uint16_t version, const ocw_set_priority *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_PRIORITY);
    uint8_t n = m->count > OCW_MAX_PRIORITY ? (uint8_t)OCW_MAX_PRIORITY : m->count;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) ocw_w_u64(w, m->people[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_priority(ocw_rbuf *p, uint64_t *people, uint8_t cap, uint8_t *out_n) {
    uint8_t n = ocw_r_u8(p);
    for (uint8_t i = 0; i < n && !p->underflow; i++) {
        uint64_t id = ocw_r_u64(p);
        if (i < cap) people[i] = id;
    }
    *out_n = n > cap ? cap : n;
    return r_done(p);
}

ocw_result ocw_encode_alert_prefs(ocw_wbuf *w, uint16_t version, const ocw_alert_prefs *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ALERT_PREFS);
    uint8_t nt = m->n_terms > OCW_MAX_KEYWORDS ? (uint8_t)OCW_MAX_KEYWORDS : m->n_terms;
    ocw_w_u8(w, nt);
    for (uint8_t i = 0; i < nt; i++) ocw_w_str(w, m->terms[i]);
    uint8_t np = m->n_people > OCW_MAX_PRIORITY ? (uint8_t)OCW_MAX_PRIORITY : m->n_people;
    ocw_w_u8(w, np);
    for (uint8_t i = 0; i < np; i++) ocw_w_u64(w, m->people[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_alert_prefs(ocw_rbuf *p, ocw_slice *terms, uint8_t tcap, uint8_t *out_nt,
                                uint64_t *people, uint8_t pcap, uint8_t *out_np) {
    uint8_t nt = ocw_r_u8(p);
    for (uint8_t i = 0; i < nt && !p->underflow; i++) {
        ocw_slice t = ocw_r_str(p);
        if (i < tcap) terms[i] = t;
    }
    *out_nt = nt > tcap ? tcap : nt;
    uint8_t np = ocw_r_u8(p);
    for (uint8_t i = 0; i < np && !p->underflow; i++) {
        uint64_t id = ocw_r_u64(p);
        if (i < pcap) people[i] = id;
    }
    *out_np = np > pcap ? pcap : np;
    return r_done(p);
}

/* --- Threads, aggregated (REQ-062, ARCH-104) ----------------------------- */

ocw_result ocw_encode_list_threads(ocw_wbuf *w, uint16_t version, const ocw_list_threads *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_THREADS);
    ocw_w_u8(w, m->filter);
    return frame_end(w, off);
}

ocw_result ocw_decode_list_threads(ocw_rbuf *p, ocw_list_threads *m) {
    uint8_t f = ocw_r_u8(p);
    /* An empty body is the original question, as LIST_ACTIVITY's is. */
    if (p->underflow) { p->underflow = 0; f = OCW_THREADF_ALL; }
    m->filter = f;
    return OCW_OK;
}

ocw_result ocw_encode_thread_summary(ocw_wbuf *w, uint16_t version, const ocw_thread_summary *m) {
    size_t off = frame_begin(w, version, OCW_MSG_THREAD_SUMMARY);
    ocw_w_u64(w, m->root_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->root_author);
    ocw_w_u64(w, m->root_at);
    ocw_w_u64(w, m->last_reply_at);
    ocw_w_u32(w, m->reply_count);
    ocw_w_u32(w, m->unread);
    ocw_w_u8(w, m->following);
    ocw_w_str(w, m->preview);
    ocw_w_u8(w, m->action);
    return frame_end(w, off);
}

ocw_result ocw_decode_thread_summary(ocw_rbuf *p, ocw_thread_summary *m) {
    m->root_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->root_author = ocw_r_u64(p);
    m->root_at = ocw_r_u64(p);
    m->last_reply_at = ocw_r_u64(p);
    m->reply_count = ocw_r_u32(p);
    m->unread = ocw_r_u32(p);
    m->following = ocw_r_u8(p);
    m->preview = ocw_r_str(p);
    m->action = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_encode_threads(ocw_wbuf *w, uint16_t version, const ocw_threads *m) {
    size_t off = frame_begin(w, version, OCW_MSG_THREADS);
    ocw_w_u32(w, m->count);
    return frame_end(w, off);
}

ocw_result ocw_decode_threads(ocw_rbuf *p, ocw_threads *m) {
    m->count = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_encode_set_thread_follow(ocw_wbuf *w, uint16_t version, const ocw_set_thread_follow *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_THREAD_FOLLOW);
    ocw_w_u64(w, m->root_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->on);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_thread_follow(ocw_rbuf *p, ocw_set_thread_follow *m) {
    m->root_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->on = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_encode_mark_thread_read(ocw_wbuf *w, uint16_t version, const ocw_mark_thread_read *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MARK_THREAD_READ);
    ocw_w_u64(w, m->root_id);
    ocw_w_u64(w, m->up_to);
    return frame_end(w, off);
}

ocw_result ocw_decode_mark_thread_read(ocw_rbuf *p, ocw_mark_thread_read *m) {
    m->root_id = ocw_r_u64(p);
    m->up_to = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_snooze(ocw_rbuf *p, ocw_snooze *m) {
    m->until_ms = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_typing(ocw_wbuf *w, uint16_t version, const ocw_typing *m) {
    size_t off = frame_begin(w, version, OCW_MSG_TYPING);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->thread_root);
    return frame_end(w, off);
}

ocw_result ocw_encode_typing_update(ocw_wbuf *w, uint16_t version, const ocw_typing_update *m) {
    size_t off = frame_begin(w, version, OCW_MSG_TYPING_UPDATE);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->user_id);
    ocw_w_u64(w, m->thread_root);
    return frame_end(w, off);
}

/* --- Notification preferences (REQ-130/131) ----------------------------- */

ocw_result ocw_encode_set_notify_pref(ocw_wbuf *w, uint16_t version, const ocw_set_notify_pref *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_NOTIFY_PREF);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->level);
    return frame_end(w, off);
}

static ocw_result enc_email_prefs(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_email_prefs *m) {
    size_t off = frame_begin(w, version, type);
    ocw_w_u8(w, m->levels);
    ocw_w_u8(w, m->mentions);
    ocw_w_u16(w, m->delay_min);
    ocw_w_u8(w, m->digest);
    ocw_w_u8(w, m->digest_days);
    ocw_w_u16(w, m->digest_min);
    ocw_w_u8(w, m->new_signin);
    return frame_end(w, off);
}
ocw_result ocw_encode_set_email_prefs(ocw_wbuf *w, uint16_t version, const ocw_email_prefs *m) {
    return enc_email_prefs(w, version, OCW_MSG_SET_EMAIL_PREFS, m);
}
ocw_result ocw_encode_email_prefs(ocw_wbuf *w, uint16_t version, const ocw_email_prefs *m) {
    return enc_email_prefs(w, version, OCW_MSG_EMAIL_PREFS, m);
}

ocw_result ocw_encode_list_notify_prefs(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_NOTIFY_PREFS);
    return frame_end(w, off);
}

ocw_result ocw_encode_notify_prefs(ocw_wbuf *w, uint16_t version, const ocw_notify_prefs *m) {
    size_t off = frame_begin(w, version, OCW_MSG_NOTIFY_PREFS);
    ocw_w_u8(w, m->notify_default);      /* REQ-134 */
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->entries[i].channel_id);
        ocw_w_u8(w, m->entries[i].level);
        ocw_w_u8(w, m->entries[i].muted);
        ocw_w_u8(w, m->entries[i].follow_threads);   /* REQ-282 */
        ocw_w_u64(w, m->entries[i].muted_until_ms);  /* REQ-137, protocol 52 */
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_set_channel_thread_follow(ocw_wbuf *w, uint16_t version, const ocw_set_channel_thread_follow *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_CHANNEL_THREAD_FOLLOW);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->on ? 1u : 0u);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_channel_thread_follow(ocw_rbuf *p, ocw_set_channel_thread_follow *m) {
    m->channel_id = ocw_r_u64(p);
    m->on = ocw_r_u8(p);
    if (m->on > 1) return OCW_E_MALFORMED;   /* a flag, nothing else */
    return r_done(p);
}

ocw_result ocw_decode_set_notify_pref(ocw_rbuf *p, ocw_set_notify_pref *m) {
    m->channel_id = ocw_r_u64(p);
    m->level = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_encode_register_device_token(ocw_wbuf *w, uint16_t version, const ocw_register_device_token *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REGISTER_DEVICE_TOKEN);
    ocw_w_u8(w, m->platform);
    ocw_w_str(w, m->token);
    return frame_end(w, off);
}

int ocw_device_token_ok(const uint8_t *tok, size_t len) {
    if (!tok || len == 0 || len >= OCW_DEVICE_TOKEN_MAX) return 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = tok[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == ':' || c == '.')) return 0;
    }
    return 1;
}

const char *ocw_error_text(uint16_t code) {
    switch (code) {
    case OCW_ERR_VERSION_TOO_OLD: return "this app is too old for the workspace: update it";
    case OCW_ERR_VERSION_TOO_NEW: return "the workspace is older than this app";
    case OCW_ERR_MALFORMED_FRAME: return "the workspace could not read a request";
    case OCW_ERR_FRAME_TOO_LARGE: return "that was too large to send";
    case OCW_ERR_UNEXPECTED_MSG_TYPE: return "the workspace did not expect that request";
    case OCW_ERR_VERSION_MISMATCH: return "the connection's version changed: reconnecting";
    case OCW_ERR_AUTH_REQUIRED: return "sign in first";
    case OCW_ERR_AUTH_INVALID_TOKEN: return "the sign-in was not accepted";
    case OCW_ERR_AUTH_RATE_LIMITED: return "too many attempts: try again in a minute";
    case OCW_ERR_USER_LIMIT: return "this workspace is full";
    case OCW_ERR_AUTH_NOT_ALLOWED: return "this account isn't allowed in this workspace";
    case OCW_ERR_AUTH_SOURCE_UNAVAILABLE: return "this way of signing in isn't available right now";
    case OCW_ERR_AUTH_PENDING: return "waiting for the code to be approved";
    case OCW_ERR_AUTH_SLOW_DOWN: return "waiting for the code to be approved";
    case OCW_ERR_AUTH_EXPIRED: return "the code expired: start again";
    case OCW_ERR_AUTH_DENIED: return "the sign-in was declined";
    case OCW_ERR_AUTH_SETUP_REQUIRED: return "this workspace requires two-step sign-in: set it up, then sign in";
    case OCW_ERR_AUTH_USE_PROVIDER: return "this address signs in here with Google or Microsoft: use that";
    case OCW_ERR_BODY_TOO_LARGE: return "that message is too long";
    case OCW_ERR_NOT_A_MEMBER: return "you are not in that channel";
    case OCW_ERR_UNKNOWN_CHANNEL: return "that channel no longer exists";
    case OCW_ERR_SEND_RATE_LIMITED: return "slow down: too many messages at once";
    case OCW_ERR_FORBIDDEN: return "you are not allowed to do that";
    case OCW_ERR_LAST_OWNER: return "a workspace needs at least one owner";
    case OCW_ERR_UNKNOWN_MESSAGE: return "that message no longer exists";
    case OCW_ERR_INVALID_CHANNEL: return "that is not a valid channel name";
    case OCW_ERR_INVALID_REACTION: return "that is not a valid reaction";
    case OCW_ERR_ATTACHMENT_TOO_LARGE: return "that file is too large";
    case OCW_ERR_UNKNOWN_ATTACHMENT: return "that file is not available";
    case OCW_ERR_STORAGE_FULL: return "upload refused: the server is low on storage";
    case OCW_ERR_ATTACHMENT_GONE: return "attachment is no longer available (reclaimed by the server's storage policy)";
    case OCW_ERR_INVALID_DEVICE_TOKEN: return "this device could not be registered for notifications";
    case OCW_ERR_TRANSFER_PROTOCOL: return "the file transfer failed: try again";
    case OCW_ERR_UNKNOWN_WEBHOOK: return "that webhook no longer exists";
    case OCW_ERR_CHANNEL_EXISTS: return "a channel of that name already exists";
    case OCW_ERR_TOO_MANY_PINS: return "this channel has as many pins as it can hold";
    case OCW_ERR_CHANNEL_ARCHIVED: return "this channel is archived and read-only";
    case OCW_ERR_INVALID_MESSAGE: return "there is nothing to send";
    case OCW_ERR_MEDIA_INVALID: return "that video could not be attached";
    case OCW_ERR_MEDIA_TOO_LARGE: return "that video is too large";
    case OCW_ERR_NOT_RENDERABLE: return "there is nothing in that message to read aloud";
    case OCW_ERR_TTS_UNAVAILABLE: return "read-aloud isn't available right now";
    case OCW_ERR_CALL_UNAVAILABLE: return "calls aren't available right now";
    case OCW_ERR_SEGMENT_TOO_LONG: return "that was too long to transcribe";
    case OCW_ERR_STT_UNAVAILABLE: return "voice input isn't available right now";
    case OCW_ERR_CALL_FULL: return "the call is full";
    case OCW_ERR_NOT_CALL_STARTER: return "only the person who started the call can end it for everyone";
    case OCW_ERR_NOT_IN_CALL: return "you are not in that call";
    case OCW_ERR_INVITE_UNREDEEMABLE: return "this workspace signs nobody in by email address: invite with a token instead";
    case OCW_ERR_GROUP_HANDLE_TAKEN: return "something already answers to that @name";
    case OCW_ERR_UNKNOWN_GROUP: return "that group no longer exists";
    case OCW_ERR_MEMBER_VIA_GROUP: return "they are in the channel through a group: change the group instead";
    case OCW_ERR_INVALID_GROUP: return "that group's name or handle is not valid, or there are too many";
    case OCW_ERR_DEMO_LIMIT: return "this is a public demo, and that is limited for the day";
    case OCW_ERR_INVALID_POLL: return "a poll needs a question and two to ten options, and a vote only options it has";
    case OCW_ERR_POLL_CLOSED: return "the poll has closed";
    case OCW_ERR_POLL_HAS_VOTES: return "people have voted, so the options and settings can no longer change";
    case OCW_ERR_TODO_NO_EDIT:   return "a message with a to-do list can't be edited";
    case OCW_ERR_TODO_INVALID:   return "that title or task is blank or too long";
    case OCW_ERR_TODO_DUPLICATE: return "the list already has a task with that name";
    case OCW_ERR_TODO_FULL:      return "the list already has 200 tasks";
    case OCW_ERR_EDIT_WINDOW_CLOSED: return "this workspace no longer lets you change or delete that message";
    case OCW_ERR_WORKSPACE_SENDER: return "messages from the workspace take no replies";
    case OCW_ERR_CANNOT_MOVE:      return "that message can't be moved there";
    case OCW_ERR_DM_REFUSED:       return "you can't start a conversation with this person";
    case OCW_ERR_INVALID_PROFILE_FIELD:
        return "a profile field needs a label and there can be 20; a value is at most 200 bytes, a link starting https://";
    case OCW_ERR_INVALID_OUT_OF_OFFICE:
        return "out of office needs an end after its start, and a message of at most 280 bytes";
    case OCW_ERR_DM_EXISTS: return "those people already have a conversation together: it is open instead";
    case OCW_ERR_TOO_MANY_DRAFTS: return "this conversation already keeps ten named drafts";
    case OCW_ERR_EMOJI_LIMIT:
        return "this workspace already has 512 custom emoji: delete one before adding another";
    case OCW_ERR_CALLS_RESTRICTED:
        return "only some people may start a call from this channel";
    case OCW_ERR_FOLDER_LIMIT:
        return "you can have 50 folders, of up to 500 files each";
    case OCW_ERR_UNKNOWN_FOLDER:
        return "no such folder, or a folder name that is blank or longer than 64 bytes";
    case OCW_ERR_FEED_LIMIT:
        return "a channel can follow at most 10 feeds";
    case OCW_ERR_FEED_INVALID:
        return "a feed's address must start with http:// or https://, and a channel follows each feed once";
    case OCW_ERR_DLP_BLOCKED:
        return "Not sent: this workspace's content check refused it";
    case OCW_ERR_DLP_UNAVAILABLE:
        return "Not sent: content checking is unavailable, try again";
    case OCW_ERR_EMOJI_ALIAS_LIMIT:
        return "that emoji has kept as many old names as it can: add it again under the new name instead";
    case OCW_ERR_EXPORT_UNAVAILABLE:
        return "a copy for other players isn't available here right now";
    case OCW_ERR_CALL_SUBJECT:
        return "a call needs a subject, of at most 200 bytes";
    case OCW_ERR_RECORDING_UNAVAILABLE:
        return "calls can't be recorded here right now";
    case OCW_ERR_PREVIEW_MISSING:
        return "this image has no preview: the whole image is shown instead";
    case OCW_ERR_PREVIEW_RUNG:
        return "that preview size doesn't exist";
    case OCW_ERR_UNKNOWN_SCOPE:
        return "a token can only be given the kinds of access listed";
    case OCW_ERR_TOO_MANY_TOKENS:
        return "this agent already has as many tokens as it can hold: revoke one first";
    case OCW_ERR_UNKNOWN_CODE:
        return "no AI client is waiting on that code: check it, or start again from the client";
    case OCW_ERR_UNKNOWN_CONNECTION:
        return "that connection is gone";
    case OCW_ERR_BAD_LIFETIME:
        return "a connection lasts for ever, or 30, 90 or 365 days";
    case OCW_ERR_CONNECTIONS_OFF:
        return "this workspace does not let people connect AI clients";
    case OCW_ERR_WEBHOOK_URL:
        return "a webhook's address must start with https://";
    case OCW_ERR_WEBHOOK_EVENT:
        return "a webhook can only be sent the events listed";
    case OCW_ERR_WEBHOOK_UNVERIFIED:
        return "that address did not answer the check, so the webhook was not saved";
    case OCW_ERR_APP_REFUSED:
        return "that app was refused";
    case OCW_ERR_WEBHOOK_LIMIT:
        return "This workspace has 32 outgoing webhooks, the most it can have. Delete one to add another.";
    case OCW_ERR_RELEASE_NOTES_UNAVAILABLE:
        return "the release notes could not be fetched: see the notes page instead";
    case OCW_ERR_SIGNUP_LIMITED: return "too many accounts were made from this address; try again in an hour";
    case OCW_ERR_INTERNAL: return "the workspace had a problem: try again";
    default: return NULL;
    }
}

ocw_result ocw_decode_register_device_token(ocw_rbuf *p, ocw_register_device_token *m) {
    m->platform = ocw_r_u8(p);
    m->token = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_unregister_device_token(ocw_wbuf *w, uint16_t version, ocw_slice token) {
    size_t off = frame_begin(w, version, OCW_MSG_UNREGISTER_DEVICE_TOKEN);
    ocw_w_str(w, token);
    return frame_end(w, off);
}

ocw_result ocw_decode_unregister_device_token(ocw_rbuf *p, ocw_slice *token) {
    *token = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_device_token_ack(ocw_wbuf *w, uint16_t version, const ocw_device_token_ack *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DEVICE_TOKEN_ACK);
    ocw_w_u8(w, m->ok);
    ocw_w_u16(w, m->code);
    return frame_end(w, off);
}

ocw_result ocw_decode_device_token_ack(ocw_rbuf *p, ocw_device_token_ack *m) {
    m->ok = ocw_r_u8(p);
    m->code = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_decode_list_notify_prefs(ocw_rbuf *p) {
    return r_done(p);   /* empty payload */
}

ocw_result ocw_decode_notify_prefs(ocw_rbuf *p, ocw_notify_pref_entry *entries, uint16_t cap,
                                 uint16_t *out_count, uint8_t *out_default) {
    uint8_t dflt = ocw_r_u8(p);                 /* REQ-134 */
    if (out_default) *out_default = dflt;
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        uint64_t cid = ocw_r_u64(p);
        uint8_t level = ocw_r_u8(p);
        uint8_t muted = ocw_r_u8(p);
        uint8_t follow = ocw_r_u8(p);
        uint64_t until = ocw_r_u64(p);
        if (i < cap) { entries[i].channel_id = cid; entries[i].level = level;
                       entries[i].muted = muted; entries[i].follow_threads = follow;
                       entries[i].muted_until_ms = until; }
    }
    return r_done(p);
}

/* --- Drafts (REQ-223, ARCH-101) ------------------------------------------ */

ocw_result ocw_encode_set_draft(ocw_wbuf *w, uint16_t version, const ocw_set_draft *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_DRAFT);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->thread_root);
    ocw_w_str(w, m->recipients);
    ocw_w_str(w, m->body);
    ocw_w_u64(w, m->draft_id);
    ocw_w_str(w, m->name);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_drafts(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_DRAFTS);
    return frame_end(w, off);
}

ocw_result ocw_encode_draft(ocw_wbuf *w, uint16_t version, const ocw_draft *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DRAFT);
    ocw_w_u64(w, m->id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->thread_root);
    ocw_w_u64(w, m->updated_ms);
    ocw_w_str(w, m->recipients);
    ocw_w_str(w, m->body);
    ocw_w_str(w, m->name);
    return frame_end(w, off);
}

ocw_result ocw_encode_drafts(ocw_wbuf *w, uint16_t version, const ocw_drafts *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DRAFTS);
    ocw_w_u16(w, m->count);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_draft(ocw_rbuf *p, ocw_set_draft *m) {
    m->channel_id  = ocw_r_u64(p);
    m->thread_root = ocw_r_u64(p);
    m->recipients  = ocw_r_str(p);
    m->body        = ocw_r_str(p);
    m->draft_id    = ocw_r_u64(p);
    m->name        = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_draft(ocw_rbuf *p, ocw_draft *m) {
    m->id          = ocw_r_u64(p);
    m->channel_id  = ocw_r_u64(p);
    m->thread_root = ocw_r_u64(p);
    m->updated_ms  = ocw_r_u64(p);
    m->recipients  = ocw_r_str(p);
    m->body        = ocw_r_str(p);
    m->name        = ocw_r_str(p);
    return r_done(p);
}

/* --- Scheduled messages (REQ-224, ARCH-102) ------------------------------ */

ocw_result ocw_encode_schedule_message(ocw_wbuf *w, uint16_t version, const ocw_schedule_message *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SCHEDULE_MESSAGE);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->thread_root);
    ocw_w_u64(w, m->send_at_ms);
    ocw_w_str(w, m->body);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_scheduled(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_SCHEDULED);
    return frame_end(w, off);
}

ocw_result ocw_encode_cancel_scheduled(ocw_wbuf *w, uint16_t version, const ocw_cancel_scheduled *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CANCEL_SCHEDULED);
    ocw_w_u64(w, m->id);
    return frame_end(w, off);
}

ocw_result ocw_encode_update_scheduled(ocw_wbuf *w, uint16_t version, const ocw_update_scheduled *m) {
    size_t off = frame_begin(w, version, OCW_MSG_UPDATE_SCHEDULED);
    ocw_w_u64(w, m->id);
    ocw_w_u64(w, m->send_at_ms);
    ocw_w_str(w, m->body);
    return frame_end(w, off);
}

ocw_result ocw_encode_scheduled(ocw_wbuf *w, uint16_t version, const ocw_scheduled *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SCHEDULED);
    ocw_w_u64(w, m->id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->thread_root);
    ocw_w_u64(w, m->send_at_ms);
    ocw_w_u64(w, m->created_ms);
    ocw_w_u8 (w, m->state);
    ocw_w_str(w, m->fail_reason);
    ocw_w_str(w, m->body);
    return frame_end(w, off);
}

ocw_result ocw_encode_scheduled_list(ocw_wbuf *w, uint16_t version, const ocw_scheduled_list *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SCHEDULED_LIST);
    ocw_w_u16(w, m->count);
    return frame_end(w, off);
}

ocw_result ocw_decode_schedule_message(ocw_rbuf *p, ocw_schedule_message *m) {
    m->channel_id  = ocw_r_u64(p);
    m->thread_root = ocw_r_u64(p);
    m->send_at_ms  = ocw_r_u64(p);
    m->body        = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_cancel_scheduled(ocw_rbuf *p, ocw_cancel_scheduled *m) {
    m->id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_update_scheduled(ocw_rbuf *p, ocw_update_scheduled *m) {
    m->id         = ocw_r_u64(p);
    m->send_at_ms = ocw_r_u64(p);
    m->body       = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_scheduled(ocw_rbuf *p, ocw_scheduled *m) {
    m->id          = ocw_r_u64(p);
    m->channel_id  = ocw_r_u64(p);
    m->thread_root = ocw_r_u64(p);
    m->send_at_ms  = ocw_r_u64(p);
    m->created_ms  = ocw_r_u64(p);
    m->state       = ocw_r_u8(p);
    m->fail_reason = ocw_r_str(p);
    m->body        = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_scheduled_list(ocw_rbuf *p, ocw_scheduled_list *m) {
    m->count = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_decode_drafts(ocw_rbuf *p, ocw_drafts *m) {
    m->count = ocw_r_u16(p);
    return r_done(p);
}

/* --- Synced client settings bucket -------------------------------------- */

ocw_result ocw_encode_set_client_setting(ocw_wbuf *w, uint16_t version, const ocw_set_client_setting *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_CLIENT_SETTING);
    ocw_w_str(w, m->client_type);
    ocw_w_str(w, m->key);
    ocw_w_str(w, m->value);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_client_settings(ocw_wbuf *w, uint16_t version, const ocw_list_client_settings *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_CLIENT_SETTINGS);
    ocw_w_str(w, m->client_type);
    return frame_end(w, off);
}

/* Storage usage report (REQ-214). Fixed-width fields only, so it needs no
 * length prefixes and stays trivially forward-compatible: a later version can
 * append fields and an older client simply stops reading early. */
ocw_result ocw_encode_audit_query(ocw_wbuf *w, uint16_t version, const ocw_audit_query *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUDIT_QUERY);
    ocw_w_u64(w, m->before_ms);
    ocw_w_u16(w, m->limit);
    ocw_w_u8(w, m->family);
    ocw_w_u64(w, m->actor_id);
    ocw_w_str(w, m->action);
    return frame_end(w, off);
}

ocw_result ocw_decode_audit_query(ocw_rbuf *r, ocw_audit_query *m) {
    m->before_ms = ocw_r_u64(r);
    m->limit = ocw_r_u16(r);
    m->family = ocw_r_u8(r);
    m->actor_id = ocw_r_u64(r);
    m->action = ocw_r_str(r);
    return r_done(r);
}

ocw_result ocw_encode_audit_page(ocw_wbuf *w, uint16_t version, const ocw_audit_page *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUDIT_PAGE);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        const ocw_audit_entry *e = &m->entries[i];
        ocw_w_u64(w, e->at_ms);
        ocw_w_u64(w, e->actor_id);
        ocw_w_u64(w, e->target_id);
        ocw_w_u8(w, e->family);
        ocw_w_u8(w, e->outcome);
        ocw_w_str(w, e->actor_name);
        ocw_w_str(w, e->action);
        ocw_w_str(w, e->target);
        ocw_w_str(w, e->detail);
        ocw_w_u64(w, e->channel_id);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_audit_page(ocw_rbuf *r, ocw_audit_entry *out, uint16_t cap, uint16_t *n) {
    uint16_t count = ocw_r_u16(r);
    if (count > cap) count = cap;          /* clamp: never write past the caller's array */
    for (uint16_t i = 0; i < count; i++) {
        out[i].at_ms     = ocw_r_u64(r);
        out[i].actor_id  = ocw_r_u64(r);
        out[i].target_id = ocw_r_u64(r);
        out[i].family    = ocw_r_u8(r);
        out[i].outcome   = ocw_r_u8(r);
        out[i].actor_name = ocw_r_str(r);
        out[i].action     = ocw_r_str(r);
        out[i].target     = ocw_r_str(r);
        out[i].detail     = ocw_r_str(r);
        out[i].channel_id = ocw_r_u64(r);
    }
    *n = count;
    return r_done(r);
}

ocw_result ocw_encode_storage_status(ocw_wbuf *w, uint16_t version, const ocw_storage_status *m) {
    size_t off = frame_begin(w, version, OCW_MSG_STORAGE_STATUS);
    ocw_w_u64(w, m->total_bytes);
    ocw_w_u64(w, m->avail_bytes);
    ocw_w_u64(w, m->attach_bytes);
    ocw_w_u64(w, m->attach_count);
    ocw_w_u64(w, m->reclaimed_orphan);
    ocw_w_u64(w, m->reclaimed_expired);
    ocw_w_u64(w, m->reclaimed_evicted);
    ocw_w_u64(w, m->last_reclaim_ms);
    ocw_w_u64(w, m->max_age_days);
    ocw_w_u64(w, m->reserve_bytes);
    ocw_w_u8(w, m->evict_enabled);
    ocw_w_u8(w, m->under_pressure);
    return frame_end(w, off);
}

ocw_result ocw_decode_storage_status(ocw_rbuf *r, ocw_storage_status *m) {
    m->total_bytes      = ocw_r_u64(r);
    m->avail_bytes      = ocw_r_u64(r);
    m->attach_bytes     = ocw_r_u64(r);
    m->attach_count     = ocw_r_u64(r);
    m->reclaimed_orphan = ocw_r_u64(r);
    m->reclaimed_expired= ocw_r_u64(r);
    m->reclaimed_evicted= ocw_r_u64(r);
    m->last_reclaim_ms  = ocw_r_u64(r);
    m->max_age_days     = ocw_r_u64(r);
    m->reserve_bytes    = ocw_r_u64(r);
    m->evict_enabled    = ocw_r_u8(r);
    m->under_pressure   = ocw_r_u8(r);
    return r_done(r);
}

ocw_result ocw_encode_usage_req(ocw_wbuf *w, uint16_t version, const ocw_usage_req *m) {
    size_t off = frame_begin(w, version, OCW_MSG_USAGE_REQ);
    ocw_w_u16(w, m->days);
    return frame_end(w, off);
}

ocw_result ocw_decode_usage_req(ocw_rbuf *r, ocw_usage_req *m) {
    m->days = ocw_r_u16(r);
    return r_done(r);
}

ocw_result ocw_encode_usage(ocw_wbuf *w, uint16_t version, const ocw_usage *m) {
    if (m->n_days > OCW_USAGE_MAX_DAYS || m->n_weeks > OCW_USAGE_MAX_WEEKS ||
        m->n_channels > OCW_USAGE_TOP_CHANNELS)
        return OCW_E_OVERFLOW;
    size_t off = frame_begin(w, version, OCW_MSG_USAGE);
    ocw_w_u16(w, m->days);
    ocw_w_u16(w, m->n_days);
    for (uint16_t i = 0; i < m->n_days; i++) {
        ocw_w_u32(w, m->day[i].day);
        ocw_w_u32(w, m->day[i].active);
        ocw_w_u32(w, m->day[i].messages);
    }
    ocw_w_u16(w, m->n_weeks);
    for (uint16_t i = 0; i < m->n_weeks; i++) {
        ocw_w_u32(w, m->week[i].week);
        ocw_w_u32(w, m->week[i].active);
    }
    ocw_w_u16(w, m->n_channels);
    for (uint16_t i = 0; i < m->n_channels; i++) {
        ocw_w_u64(w, m->channel[i].channel_id);
        ocw_w_u32(w, m->channel[i].messages);
        ocw_w_u8(w, m->channel[i].is_private);
        ocw_w_str(w, m->channel[i].name);
    }
    ocw_w_u32(w, m->heavy_budget_mb);
    ocw_w_u32(w, m->heavy_held_mb);
    for (int i = 0; i < OCW_HEAVY_STREAMS; i++) ocw_w_u16(w, m->heavy_waiting[i]);
    return frame_end(w, off);
}

ocw_result ocw_encode_heavy_queued(ocw_wbuf *w, uint16_t version, const ocw_heavy_queued *m) {
    size_t off = frame_begin(w, version, OCW_MSG_HEAVY_QUEUED);
    ocw_w_u8(w, m->kind);
    ocw_w_u64(w, m->id);
    return frame_end(w, off);
}

ocw_result ocw_decode_heavy_queued(ocw_rbuf *p, ocw_heavy_queued *m) {
    m->kind = ocw_r_u8(p);
    m->id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_usage(ocw_rbuf *r, ocw_usage *m, ocw_usage_day *days, ocw_usage_week *weeks,
                          ocw_usage_channel *channels) {
    memset(m, 0, sizeof *m);
    m->days = ocw_r_u16(r);
    uint16_t n = ocw_r_u16(r);
    if (n > OCW_USAGE_MAX_DAYS) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < n; i++) {
        days[i].day      = ocw_r_u32(r);
        days[i].active   = ocw_r_u32(r);
        days[i].messages = ocw_r_u32(r);
    }
    m->n_days = n; m->day = days;
    n = ocw_r_u16(r);
    if (n > OCW_USAGE_MAX_WEEKS) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < n; i++) {
        weeks[i].week   = ocw_r_u32(r);
        weeks[i].active = ocw_r_u32(r);
    }
    m->n_weeks = n; m->week = weeks;
    n = ocw_r_u16(r);
    if (n > OCW_USAGE_TOP_CHANNELS) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < n; i++) {
        channels[i].channel_id = ocw_r_u64(r);
        channels[i].messages   = ocw_r_u32(r);
        channels[i].is_private = ocw_r_u8(r);
        channels[i].name       = ocw_r_str(r);
    }
    m->n_channels = n; m->channel = channels;
    m->heavy_budget_mb = ocw_r_u32(r);
    m->heavy_held_mb = ocw_r_u32(r);
    for (int i = 0; i < OCW_HEAVY_STREAMS; i++) m->heavy_waiting[i] = ocw_r_u16(r);
    return r_done(r);
}

ocw_result ocw_encode_set_user_mute(ocw_wbuf *w, uint16_t version, const ocw_set_user_mute *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_USER_MUTE);
    ocw_w_u64(w, m->muted_id);
    ocw_w_u8(w, m->on ? 1 : 0);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_user_mute(ocw_rbuf *r, ocw_set_user_mute *m) {
    m->muted_id = ocw_r_u64(r);
    m->on = ocw_r_u8(r);
    return r_done(r);
}

ocw_result ocw_encode_muted_users(ocw_wbuf *w, uint16_t version, const ocw_muted_users *m) {
    if (m->count > OCW_MAX_MUTED_USERS) return OCW_E_OVERFLOW;
    size_t off = frame_begin(w, version, OCW_MSG_MUTED_USERS);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) ocw_w_u64(w, m->ids[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_muted_users(ocw_rbuf *r, uint64_t *ids, uint16_t *out_n) {
    uint16_t n = ocw_r_u16(r);
    if (n > OCW_MAX_MUTED_USERS) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < n; i++) ids[i] = ocw_r_u64(r);
    *out_n = n;
    return r_done(r);
}

ocw_result ocw_encode_set_search_exclude(ocw_wbuf *w, uint16_t version, const ocw_set_search_exclude *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_SEARCH_EXCLUDE);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->on ? 1 : 0);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_search_exclude(ocw_rbuf *r, ocw_set_search_exclude *m) {
    m->channel_id = ocw_r_u64(r);
    m->on = ocw_r_u8(r);
    return r_done(r);
}

ocw_result ocw_encode_search_excluded(ocw_wbuf *w, uint16_t version, const ocw_search_excluded *m) {
    if (m->count > OCW_MAX_SEARCH_EXCLUDED) return OCW_E_OVERFLOW;
    size_t off = frame_begin(w, version, OCW_MSG_SEARCH_EXCLUDED);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) ocw_w_u64(w, m->ids[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_search_excluded(ocw_rbuf *r, uint64_t *ids, uint16_t *out_n) {
    uint16_t n = ocw_r_u16(r);
    if (n > OCW_MAX_SEARCH_EXCLUDED) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < n; i++) ids[i] = ocw_r_u64(r);
    *out_n = n;
    return r_done(r);
}

ocw_result ocw_encode_set_block(ocw_wbuf *w, uint16_t version, const ocw_set_block *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_BLOCK);
    ocw_w_u64(w, m->blocked_id);
    ocw_w_u8(w, m->on ? 1 : 0);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_block(ocw_rbuf *r, ocw_set_block *m) {
    m->blocked_id = ocw_r_u64(r);
    m->on = ocw_r_u8(r);
    return r_done(r);
}

ocw_result ocw_encode_blocks(ocw_wbuf *w, uint16_t version, const ocw_blocks *m) {
    if (m->count > OCW_MAX_BLOCKS) return OCW_E_OVERFLOW;
    size_t off = frame_begin(w, version, OCW_MSG_BLOCKS);
    ocw_w_u8(w, m->dm_privacy);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) ocw_w_u64(w, m->ids[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_blocks(ocw_rbuf *r, uint8_t *dm_privacy, uint64_t *ids, uint16_t *out_n) {
    *dm_privacy = ocw_r_u8(r);
    uint16_t n = ocw_r_u16(r);
    if (n > OCW_MAX_BLOCKS) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < n; i++) ids[i] = ocw_r_u64(r);
    *out_n = n;
    return r_done(r);
}

ocw_result ocw_encode_list_blocks(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_BLOCKS);
    return frame_end(w, off);
}

ocw_result ocw_encode_block_list(ocw_wbuf *w, uint16_t version, const ocw_block_list *m) {
    if (m->count > OCW_BLOCK_LIST_MAX) return OCW_E_OVERFLOW;
    size_t off = frame_begin(w, version, OCW_MSG_BLOCK_LIST);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->entries[i].blocker_id);
        ocw_w_u64(w, m->entries[i].blocked_id);
        ocw_w_u64(w, m->entries[i].since_ms);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_block_list(ocw_rbuf *r, ocw_block_entry *out, uint16_t *out_n) {
    uint16_t n = ocw_r_u16(r);
    if (n > OCW_BLOCK_LIST_MAX) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < n; i++) {
        out[i].blocker_id = ocw_r_u64(r);
        out[i].blocked_id = ocw_r_u64(r);
        out[i].since_ms   = ocw_r_u64(r);
    }
    *out_n = n;
    return r_done(r);
}

ocw_result ocw_encode_set_dm_privacy(ocw_wbuf *w, uint16_t version, uint8_t value) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_DM_PRIVACY);
    ocw_w_u8(w, value);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_dm_privacy(ocw_rbuf *r, uint8_t *value) {
    *value = ocw_r_u8(r);
    return r_done(r);
}

ocw_result ocw_encode_client_settings(ocw_wbuf *w, uint16_t version, const ocw_client_settings *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CLIENT_SETTINGS);
    ocw_w_str(w, m->client_type);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_str(w, m->entries[i].key);
        ocw_w_str(w, m->entries[i].value);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_set_client_setting(ocw_rbuf *p, ocw_set_client_setting *m) {
    m->client_type = ocw_r_str(p);
    m->key = ocw_r_str(p);
    m->value = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_list_client_settings(ocw_rbuf *p, ocw_list_client_settings *m) {
    m->client_type = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_client_settings(ocw_rbuf *p, ocw_client_settings *m,
                                    ocw_client_setting_entry *entries, uint16_t cap) {
    m->client_type = ocw_r_str(p);
    uint16_t count = ocw_r_u16(p);
    m->count = count;
    m->entries = entries;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_slice k = ocw_r_str(p);
        ocw_slice v = ocw_r_str(p);
        if (i < cap) { entries[i].key = k; entries[i].value = v; }
    }
    if (m->count > cap) m->count = cap;
    return r_done(p);
}

/* --- Audio call signaling (REQ-150, REQ-301-305) ------------------------- */

/* A fixed-width run of bytes with no length prefix: a device key is always 32. */
static void w_raw(ocw_wbuf *w, const uint8_t *b, size_t n) {
    uint8_t *p = w_reserve(w, n);
    if (p) memcpy(p, b, n);
}

static void r_raw(ocw_rbuf *r, uint8_t *b, size_t n) {
    const uint8_t *p = r_take(r, n);
    if (p) memcpy(b, p, n);
    else   memset(b, 0, n);
}

static void w_call_parts(ocw_wbuf *w, uint16_t n, const ocw_call_part *parts) {
    ocw_w_u16(w, n);
    for (uint16_t i = 0; i < n; i++) {
        ocw_w_u64(w, parts[i].user_id);
        ocw_w_u8(w, parts[i].slot);
        w_raw(w, parts[i].device_key, OCW_CALL_DEVICE_KEY_LEN);
        ocw_w_u8(w, parts[i].codecs);
        ocw_w_u8(w, parts[i].flags);
    }
}

static void r_call_parts(ocw_rbuf *p, uint16_t *count, ocw_call_part *parts, uint16_t cap) {
    uint16_t n = ocw_r_u16(p);
    if (n > cap) { p->underflow = 1; return; }
    for (uint16_t i = 0; i < n && !p->underflow; i++) {
        parts[i].user_id = ocw_r_u64(p);
        parts[i].slot = ocw_r_u8(p);
        r_raw(p, parts[i].device_key, OCW_CALL_DEVICE_KEY_LEN);
        parts[i].codecs = ocw_r_u8(p);
        parts[i].flags = ocw_r_u8(p);
    }
    *count = n;
}

static void w_u64s(ocw_wbuf *w, uint16_t n, const uint64_t *v) {
    ocw_w_u16(w, n);
    for (uint16_t i = 0; i < n; i++) ocw_w_u64(w, v[i]);
}

static void r_u64s(ocw_rbuf *p, uint16_t *count, uint64_t *v, uint16_t cap) {
    uint16_t n = ocw_r_u16(p);
    if (n > cap) { p->underflow = 1; return; }
    for (uint16_t i = 0; i < n && !p->underflow; i++) v[i] = ocw_r_u64(p);
    *count = n;
}

ocw_result ocw_encode_call_start(ocw_wbuf *w, uint16_t version, const ocw_call_start *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_START);
    ocw_w_u64(w, m->from_channel);
    ocw_w_u64(w, m->from_thread);
    ocw_w_str(w, m->subject);
    w_raw(w, m->device_key, OCW_CALL_DEVICE_KEY_LEN);
    ocw_w_u8(w, m->codecs);
    w_u64s(w, m->n_invite, m->invite);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_join(ocw_wbuf *w, uint16_t version, const ocw_call_join *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_JOIN);
    ocw_w_u64(w, m->call_id);
    w_raw(w, m->device_key, OCW_CALL_DEVICE_KEY_LEN);
    ocw_w_u8(w, m->codecs);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_record(ocw_wbuf *w, uint16_t version, const ocw_call_record *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_RECORD);
    ocw_w_u64(w, m->call_id);
    ocw_w_u8(w, m->on);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_history(ocw_wbuf *w, uint16_t version, const ocw_call_history *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_HISTORY);
    ocw_w_u64(w, m->before_ms);
    ocw_w_u16(w, m->limit);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_history_page(ocw_wbuf *w, uint16_t version, const ocw_call_history_page *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_HISTORY_PAGE);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        const ocw_call_hist_entry *e = &m->entries[i];
        ocw_w_u64(w, e->call_id);
        ocw_w_str(w, e->subject);
        ocw_w_u64(w, e->starter);
        ocw_w_u64(w, e->started_at);
        ocw_w_u64(w, e->ended_at);
        ocw_w_u8(w, e->end_reason);
        ocw_w_u64(w, e->from_channel);
        ocw_w_u64(w, e->chat_channel);
        ocw_w_u16(w, e->n_people);
        ocw_w_u8(w, e->flags);
        uint8_t nf = e->n_faces <= OCW_CALL_HIST_FACES ? e->n_faces : (uint8_t)OCW_CALL_HIST_FACES;
        ocw_w_u8(w, nf);
        for (uint8_t k = 0; k < nf; k++) ocw_w_u64(w, e->faces[k]);
    }
    ocw_w_u8(w, m->more);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_detail(ocw_wbuf *w, uint16_t version, const ocw_call_detail *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_DETAIL);
    ocw_w_u64(w, m->call_id);
    ocw_w_u32(w, m->line_from);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_page(ocw_wbuf *w, uint16_t version, const ocw_call_page *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_PAGE);
    ocw_w_u64(w, m->call_id);
    ocw_w_str(w, m->subject);
    ocw_w_u64(w, m->starter);
    ocw_w_u64(w, m->started_at);
    ocw_w_u64(w, m->ended_at);
    ocw_w_u8(w, m->end_reason);
    ocw_w_u64(w, m->from_channel);
    ocw_w_u64(w, m->chat_channel);
    ocw_w_u16(w, m->n_stays);
    for (uint16_t i = 0; i < m->n_stays; i++) {
        ocw_w_u64(w, m->stays[i].user_id); ocw_w_u64(w, m->stays[i].joined_at); ocw_w_u64(w, m->stays[i].left_at);
    }
    ocw_w_u16(w, m->n_invitees);
    for (uint16_t i = 0; i < m->n_invitees; i++) {
        ocw_w_u64(w, m->invitees[i].user_id); ocw_w_u64(w, m->invitees[i].invited_by);
        ocw_w_u64(w, m->invitees[i].invited_at); ocw_w_u64(w, m->invitees[i].declined_at);
    }
    ocw_w_u16(w, m->n_events);
    for (uint16_t i = 0; i < m->n_events; i++) {
        ocw_w_u64(w, m->events[i].at); ocw_w_u64(w, m->events[i].user_id);
        ocw_w_u8(w, m->events[i].kind); ocw_w_str(w, m->events[i].detail);
    }
    ocw_w_u16(w, m->n_recordings);
    for (uint16_t i = 0; i < m->n_recordings; i++) {
        const ocw_call_recording *r = &m->recordings[i];
        ocw_w_u64(w, r->id); ocw_w_u8(w, r->state); ocw_w_u64(w, r->started_by); ocw_w_u64(w, r->started_at);
        ocw_w_u64(w, r->stopped_at); ocw_w_u32(w, r->duration_ms); ocw_w_u64(w, r->bytes); ocw_w_u64(w, r->attachment_id);
    }
    ocw_w_u8(w, m->has_transcript);
    ocw_w_str(w, m->transcript_lang);
    ocw_w_u32(w, m->n_lines_total);
    ocw_w_u32(w, m->line_from);
    ocw_w_u16(w, m->n_lines);
    for (uint16_t i = 0; i < m->n_lines; i++) {
        ocw_w_u64(w, m->lines[i].id); ocw_w_u64(w, m->lines[i].speaker);
        ocw_w_u32(w, m->lines[i].start_ms); ocw_w_u32(w, m->lines[i].end_ms); ocw_w_str(w, m->lines[i].text);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_call_delete(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_call_delete *m) {
    if (type != OCW_MSG_CALL_DELETE && type != OCW_MSG_CALL_DELETED) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, type);
    ocw_w_u64(w, m->call_id);
    ocw_w_u8(w, m->what);
    ocw_w_u64(w, m->id);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_subject(ocw_wbuf *w, uint16_t version, const ocw_call_subject *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_SUBJECT);
    ocw_w_u64(w, m->call_id);
    ocw_w_str(w, m->subject);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_leave(ocw_wbuf *w, uint16_t version, const ocw_call_leave *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_LEAVE);
    ocw_w_u64(w, m->call_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_joined(ocw_wbuf *w, uint16_t version, const ocw_call_joined *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_JOINED);
    ocw_w_u64(w, m->call_id);
    ocw_w_u16(w, m->udp_port);
    ocw_w_bytes(w, m->token);
    ocw_w_u8(w, m->slot);
    ocw_w_u32(w, m->epoch);
    ocw_w_u64(w, m->starter);
    ocw_w_u64(w, m->started_at);
    w_call_parts(w, m->count, m->parts);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_roster(ocw_wbuf *w, uint16_t version, const ocw_call_roster *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_ROSTER);
    ocw_w_u64(w, m->call_id);
    ocw_w_u32(w, m->epoch);
    w_call_parts(w, m->count, m->parts);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_invite(ocw_wbuf *w, uint16_t version, const ocw_call_invite *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_INVITE);
    ocw_w_u64(w, m->call_id);
    w_u64s(w, m->count, m->users);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_decline(ocw_wbuf *w, uint16_t version, const ocw_call_decline *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_DECLINE);
    ocw_w_u64(w, m->call_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_end(ocw_wbuf *w, uint16_t version, const ocw_call_end *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_END);
    ocw_w_u64(w, m->call_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_state(ocw_wbuf *w, uint16_t version, const ocw_call_state *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_STATE);
    ocw_w_u64(w, m->call_id);
    ocw_w_str(w, m->subject);
    ocw_w_u64(w, m->starter);
    ocw_w_u64(w, m->started_at);
    ocw_w_u64(w, m->from_channel);
    ocw_w_u64(w, m->chat_channel);
    ocw_w_u8(w, m->flags);
    ocw_w_u8(w, m->ended);
    w_u64s(w, m->n_parts, m->parts);
    w_u64s(w, m->n_invited, m->invited);
    ocw_w_u64(w, m->sharer);
    ocw_w_u64(w, m->rec_by);
    uint8_t ns = m->n_sharers < OCW_MAX_CALL_SHARERS ? m->n_sharers : OCW_MAX_CALL_SHARERS;
    ocw_w_u8(w, ns);
    for (uint8_t i = 0; i < ns; i++) ocw_w_u64(w, m->sharers[i]);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_share_sub(ocw_wbuf *w, uint16_t version, const ocw_call_share_sub *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_SHARE_SUB);
    ocw_w_u64(w, m->call_id);
    ocw_w_u64(w, m->sharer);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_key(ocw_wbuf *w, uint16_t version, const ocw_call_key *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_KEY);
    ocw_w_u64(w, m->call_id);
    ocw_w_u32(w, m->epoch);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->entries[i].recipient);
        ocw_w_bytes(w, m->entries[i].sealed);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_call_key_for(ocw_wbuf *w, uint16_t version, const ocw_call_key_for *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_KEY_FOR);
    ocw_w_u64(w, m->call_id);
    ocw_w_u32(w, m->epoch);
    ocw_w_u64(w, m->sender);
    ocw_w_bytes(w, m->sealed);
    return frame_end(w, off);
}

/* --- private DMs (PRIVATE-DM.md) -------------------------------------------- */

ocw_result ocw_encode_pdm_open(ocw_wbuf *w, uint16_t version, const ocw_pdm_open *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PDM_OPEN);
    ocw_w_u64(w, m->peer); ocw_w_bytes(w, m->hs);
    return frame_end(w, off);
}

ocw_result ocw_encode_pdm_opened(ocw_wbuf *w, uint16_t version, const ocw_pdm_opened *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PDM_OPENED);
    ocw_w_u64(w, m->pdm_id); ocw_w_u64(w, m->peer);
    return frame_end(w, off);
}

ocw_result ocw_encode_pdm_invite(ocw_wbuf *w, uint16_t version, const ocw_pdm_invite *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PDM_INVITE);
    ocw_w_u64(w, m->pdm_id); ocw_w_u64(w, m->from); ocw_w_bytes(w, m->hs);
    return frame_end(w, off);
}

ocw_result ocw_encode_pdm_hs(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_pdm_hs *m) {
    size_t off = frame_begin(w, version, type);
    ocw_w_u64(w, m->pdm_id); ocw_w_bytes(w, m->hs);
    return frame_end(w, off);
}

ocw_result ocw_encode_pdm_msg(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_pdm_msg *m) {
    size_t off = frame_begin(w, version, type);
    ocw_w_u64(w, m->pdm_id); ocw_w_bytes(w, m->header); ocw_w_bytes(w, m->ct);
    return frame_end(w, off);
}

ocw_result ocw_encode_pdm_end(ocw_wbuf *w, uint16_t version, const ocw_pdm_end *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PDM_END);
    ocw_w_u64(w, m->pdm_id); ocw_w_u8(w, m->reason);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_share(ocw_wbuf *w, uint16_t version, const ocw_call_share *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_SHARE);
    ocw_w_u64(w, m->call_id);
    ocw_w_u8(w, m->on);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_media_up(ocw_wbuf *w, uint16_t version, const ocw_call_media_pkt *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_MEDIA);
    ocw_w_u16(w, m->seq);
    ocw_w_u8(w, m->stream);
    ocw_w_bytes(w, m->ct);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_media_down(ocw_wbuf *w, uint16_t version, const ocw_call_media_pkt *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_MEDIA);
    ocw_w_u64(w, m->sender);
    ocw_w_u16(w, m->seq);
    ocw_w_u8(w, m->stream);
    ocw_w_bytes(w, m->ct);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_camera(ocw_wbuf *w, uint16_t version, const ocw_call_camera *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_CAMERA);
    ocw_w_u64(w, m->call_id);
    ocw_w_u8(w, m->on);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_video_sub(ocw_wbuf *w, uint16_t version, const ocw_call_video_sub *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_VIDEO_SUB);
    ocw_w_u64(w, m->call_id);
    ocw_w_u8(w, m->all);
    w_u64s(w, m->count, m->users);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_transcribe(ocw_wbuf *w, uint16_t version, const ocw_call_transcribe *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_TRANSCRIBE);
    ocw_w_u64(w, m->call_id);
    ocw_w_u8(w, m->action);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_caption(ocw_wbuf *w, uint16_t version, const ocw_call_caption *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_CAPTION);
    ocw_w_u64(w, m->call_id);
    ocw_w_u64(w, m->speaker);
    ocw_w_u32(w, m->at_ms);
    ocw_w_lstr(w, m->text);
    return frame_end(w, off);
}

ocw_result ocw_encode_call_transcription(ocw_wbuf *w, uint16_t version, const ocw_call_transcription *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CALL_TRANSCRIPTION);
    ocw_w_u64(w, m->call_id);
    ocw_w_u8(w, m->on);
    ocw_w_u64(w, m->by);
    w_u64s(w, m->count, m->consent);
    return frame_end(w, off);
}

ocw_result ocw_decode_call_start(ocw_rbuf *p, ocw_call_start *m, uint64_t *invite, uint16_t cap) {
    m->from_channel = ocw_r_u64(p);
    m->from_thread = ocw_r_u64(p);
    m->subject = ocw_r_str(p);
    r_raw(p, m->device_key, OCW_CALL_DEVICE_KEY_LEN);
    m->codecs = ocw_r_u8(p);
    m->n_invite = 0;
    m->invite = invite;
    r_u64s(p, &m->n_invite, invite, cap);
    return r_done(p);
}

ocw_result ocw_decode_call_join(ocw_rbuf *p, ocw_call_join *m) {
    m->call_id = ocw_r_u64(p);
    r_raw(p, m->device_key, OCW_CALL_DEVICE_KEY_LEN);
    m->codecs = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_call_record(ocw_rbuf *p, ocw_call_record *m) {
    m->call_id = ocw_r_u64(p);
    m->on = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_call_history(ocw_rbuf *p, ocw_call_history *m) {
    m->before_ms = ocw_r_u64(p);
    m->limit = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_decode_call_history_page(ocw_rbuf *p, ocw_call_history_page *m, ocw_call_hist_entry *entries, uint16_t cap) {
    uint16_t n = ocw_r_u16(p);
    m->count = 0;
    m->entries = entries;
    if (n > cap) { p->underflow = 1; return r_done(p); }
    for (uint16_t i = 0; i < n && !p->underflow; i++) {
        ocw_call_hist_entry *e = &entries[i];
        e->call_id = ocw_r_u64(p);
        e->subject = ocw_r_str(p);
        e->starter = ocw_r_u64(p);
        e->started_at = ocw_r_u64(p);
        e->ended_at = ocw_r_u64(p);
        e->end_reason = ocw_r_u8(p);
        e->from_channel = ocw_r_u64(p);
        e->chat_channel = ocw_r_u64(p);
        e->n_people = ocw_r_u16(p);
        e->flags = ocw_r_u8(p);
        e->n_faces = ocw_r_u8(p);
        if (e->n_faces > OCW_CALL_HIST_FACES) { p->underflow = 1; break; }
        for (uint8_t k = 0; k < e->n_faces; k++) e->faces[k] = ocw_r_u64(p);
    }
    m->count = n;
    m->more = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_call_detail(ocw_rbuf *p, ocw_call_detail *m) {
    m->call_id = ocw_r_u64(p);
    m->line_from = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_call_page(ocw_rbuf *p, ocw_call_page *m, ocw_call_stay *stays, ocw_call_invitee *invitees,
                              ocw_call_event *events, ocw_call_recording *recordings, ocw_call_tline *lines) {
    memset(m, 0, sizeof *m);
    m->stays = stays; m->invitees = invitees; m->events = events; m->recordings = recordings; m->lines = lines;
    m->call_id = ocw_r_u64(p);
    m->subject = ocw_r_str(p);
    m->starter = ocw_r_u64(p);
    m->started_at = ocw_r_u64(p);
    m->ended_at = ocw_r_u64(p);
    m->end_reason = ocw_r_u8(p);
    m->from_channel = ocw_r_u64(p);
    m->chat_channel = ocw_r_u64(p);
    uint16_t n = ocw_r_u16(p);
    if (n > OCW_CALL_PAGE_STAYS) { p->underflow = 1; return r_done(p); }
    for (uint16_t i = 0; i < n && !p->underflow; i++) {
        stays[i].user_id = ocw_r_u64(p); stays[i].joined_at = ocw_r_u64(p); stays[i].left_at = ocw_r_u64(p);
    }
    m->n_stays = n;
    n = ocw_r_u16(p);
    if (n > OCW_CALL_PAGE_INVITEES) { p->underflow = 1; return r_done(p); }
    for (uint16_t i = 0; i < n && !p->underflow; i++) {
        invitees[i].user_id = ocw_r_u64(p); invitees[i].invited_by = ocw_r_u64(p);
        invitees[i].invited_at = ocw_r_u64(p); invitees[i].declined_at = ocw_r_u64(p);
    }
    m->n_invitees = n;
    n = ocw_r_u16(p);
    if (n > OCW_CALL_PAGE_EVENTS) { p->underflow = 1; return r_done(p); }
    for (uint16_t i = 0; i < n && !p->underflow; i++) {
        events[i].at = ocw_r_u64(p); events[i].user_id = ocw_r_u64(p);
        events[i].kind = ocw_r_u8(p); events[i].detail = ocw_r_str(p);
    }
    m->n_events = n;
    n = ocw_r_u16(p);
    if (n > OCW_CALL_PAGE_RECORDINGS) { p->underflow = 1; return r_done(p); }
    for (uint16_t i = 0; i < n && !p->underflow; i++) {
        ocw_call_recording *r = &recordings[i];
        r->id = ocw_r_u64(p); r->state = ocw_r_u8(p); r->started_by = ocw_r_u64(p); r->started_at = ocw_r_u64(p);
        r->stopped_at = ocw_r_u64(p); r->duration_ms = ocw_r_u32(p); r->bytes = ocw_r_u64(p); r->attachment_id = ocw_r_u64(p);
    }
    m->n_recordings = n;
    m->has_transcript = ocw_r_u8(p);
    m->transcript_lang = ocw_r_str(p);
    m->n_lines_total = ocw_r_u32(p);
    m->line_from = ocw_r_u32(p);
    n = ocw_r_u16(p);
    if (n > OCW_CALL_PAGE_LINES) { p->underflow = 1; return r_done(p); }
    for (uint16_t i = 0; i < n && !p->underflow; i++) {
        lines[i].id = ocw_r_u64(p); lines[i].speaker = ocw_r_u64(p);
        lines[i].start_ms = ocw_r_u32(p); lines[i].end_ms = ocw_r_u32(p); lines[i].text = ocw_r_str(p);
    }
    m->n_lines = n;
    return r_done(p);
}

ocw_result ocw_decode_call_delete(ocw_rbuf *p, ocw_call_delete *m) {
    m->call_id = ocw_r_u64(p);
    m->what = ocw_r_u8(p);
    m->id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_call_subject(ocw_rbuf *p, ocw_call_subject *m) {
    m->call_id = ocw_r_u64(p);
    m->subject = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_call_leave(ocw_rbuf *p, ocw_call_leave *m) {
    m->call_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_call_joined(ocw_rbuf *p, ocw_call_joined *m, ocw_call_part *parts, uint16_t cap) {
    m->call_id = ocw_r_u64(p);
    m->udp_port = ocw_r_u16(p);
    m->token = ocw_r_bytes(p);
    m->slot = ocw_r_u8(p);
    m->epoch = ocw_r_u32(p);
    m->starter = ocw_r_u64(p);
    m->started_at = ocw_r_u64(p);
    m->count = 0;
    m->parts = parts;
    r_call_parts(p, &m->count, parts, cap);
    return r_done(p);
}

ocw_result ocw_decode_call_roster(ocw_rbuf *p, ocw_call_roster *m, ocw_call_part *parts, uint16_t cap) {
    m->call_id = ocw_r_u64(p);
    m->epoch = ocw_r_u32(p);
    m->count = 0;
    m->parts = parts;
    r_call_parts(p, &m->count, parts, cap);
    return r_done(p);
}

ocw_result ocw_decode_call_invite(ocw_rbuf *p, ocw_call_invite *m, uint64_t *users, uint16_t cap) {
    m->call_id = ocw_r_u64(p);
    m->count = 0;
    m->users = users;
    r_u64s(p, &m->count, users, cap);
    return r_done(p);
}

ocw_result ocw_decode_call_decline(ocw_rbuf *p, ocw_call_decline *m) {
    m->call_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_call_end(ocw_rbuf *p, ocw_call_end *m) {
    m->call_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_call_state(ocw_rbuf *p, ocw_call_state *m, uint64_t *parts, uint16_t pcap,
                               uint64_t *invited, uint16_t icap) {
    m->call_id = ocw_r_u64(p);
    m->subject = ocw_r_str(p);
    m->starter = ocw_r_u64(p);
    m->started_at = ocw_r_u64(p);
    m->from_channel = ocw_r_u64(p);
    m->chat_channel = ocw_r_u64(p);
    m->flags = ocw_r_u8(p);
    m->ended = ocw_r_u8(p);
    m->n_parts = m->n_invited = 0;
    m->parts = parts;
    m->invited = invited;
    r_u64s(p, &m->n_parts, parts, pcap);
    r_u64s(p, &m->n_invited, invited, icap);
    m->sharer = ocw_r_u64(p);
    m->rec_by = ocw_r_u64(p);
    m->n_sharers = ocw_r_u8(p);
    if (m->n_sharers > OCW_MAX_CALL_SHARERS) return OCW_E_MALFORMED;
    for (uint8_t i = 0; i < m->n_sharers; i++) m->sharers[i] = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_call_share_sub(ocw_rbuf *p, ocw_call_share_sub *m) {
    m->call_id = ocw_r_u64(p);
    m->sharer = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_call_key(ocw_rbuf *p, ocw_call_key *m, ocw_call_key_entry *entries, uint16_t cap) {
    m->call_id = ocw_r_u64(p);
    m->epoch = ocw_r_u32(p);
    uint16_t n = ocw_r_u16(p);
    m->count = 0;
    m->entries = entries;
    if (n > cap) { p->underflow = 1; return r_done(p); }
    for (uint16_t i = 0; i < n && !p->underflow; i++) {
        entries[i].recipient = ocw_r_u64(p);
        entries[i].sealed = ocw_r_bytes(p);
    }
    m->count = n;
    return r_done(p);
}

ocw_result ocw_decode_call_key_for(ocw_rbuf *p, ocw_call_key_for *m) {
    m->call_id = ocw_r_u64(p);
    m->epoch = ocw_r_u32(p);
    m->sender = ocw_r_u64(p);
    m->sealed = ocw_r_bytes(p);
    return r_done(p);
}

/* The handshake and the ciphertext are opaque, but their sizes are not: a frame
 * outside them is malformed, so neither end has to guard against a giant one. */
ocw_result ocw_decode_pdm_open(ocw_rbuf *p, ocw_pdm_open *m) {
    m->peer = ocw_r_u64(p);
    m->hs = ocw_r_bytes(p);
    if (m->hs.len == 0 || m->hs.len > OCW_PDM_MAX_HS) p->underflow = 1;
    return r_done(p);
}

ocw_result ocw_decode_pdm_opened(ocw_rbuf *p, ocw_pdm_opened *m) {
    m->pdm_id = ocw_r_u64(p);
    m->peer = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_pdm_invite(ocw_rbuf *p, ocw_pdm_invite *m) {
    m->pdm_id = ocw_r_u64(p);
    m->from = ocw_r_u64(p);
    m->hs = ocw_r_bytes(p);
    if (m->hs.len == 0 || m->hs.len > OCW_PDM_MAX_HS) p->underflow = 1;
    return r_done(p);
}

ocw_result ocw_decode_pdm_hs(ocw_rbuf *p, ocw_pdm_hs *m) {
    m->pdm_id = ocw_r_u64(p);
    m->hs = ocw_r_bytes(p);
    if (m->hs.len == 0 || m->hs.len > OCW_PDM_MAX_HS) p->underflow = 1;
    return r_done(p);
}

ocw_result ocw_decode_pdm_msg(ocw_rbuf *p, ocw_pdm_msg *m) {
    m->pdm_id = ocw_r_u64(p);
    m->header = ocw_r_bytes(p);
    m->ct = ocw_r_bytes(p);
    if (m->header.len != OCW_PDM_HEADER_LEN || m->ct.len < 16 || m->ct.len > OCW_PDM_MAX_CT) p->underflow = 1;
    return r_done(p);
}

ocw_result ocw_decode_pdm_end(ocw_rbuf *p, ocw_pdm_end *m) {
    m->pdm_id = ocw_r_u64(p);
    m->reason = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_call_share(ocw_rbuf *p, ocw_call_share *m) {
    m->call_id = ocw_r_u64(p);
    m->on = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_call_media_up(ocw_rbuf *p, ocw_call_media_pkt *m) {
    m->sender = 0;
    m->seq = ocw_r_u16(p);
    m->stream = ocw_r_u8(p);
    m->ct = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_call_media_down(ocw_rbuf *p, ocw_call_media_pkt *m) {
    m->sender = ocw_r_u64(p);
    m->seq = ocw_r_u16(p);
    m->stream = ocw_r_u8(p);
    m->ct = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_call_camera(ocw_rbuf *p, ocw_call_camera *m) {
    m->call_id = ocw_r_u64(p);
    m->on = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_call_video_sub(ocw_rbuf *p, ocw_call_video_sub *m, uint64_t *users, uint16_t cap) {
    m->call_id = ocw_r_u64(p);
    m->all = ocw_r_u8(p);
    m->count = 0;
    m->users = users;
    r_u64s(p, &m->count, users, cap);
    return r_done(p);
}

ocw_result ocw_decode_call_transcribe(ocw_rbuf *p, ocw_call_transcribe *m) {
    m->call_id = ocw_r_u64(p);
    m->action = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_call_caption(ocw_rbuf *p, ocw_call_caption *m) {
    m->call_id = ocw_r_u64(p);
    m->speaker = ocw_r_u64(p);
    m->at_ms   = ocw_r_u32(p);
    m->text    = ocw_r_lstr(p);
    return r_done(p);
}

ocw_result ocw_decode_call_transcription(ocw_rbuf *p, ocw_call_transcription *m, uint64_t *consent, uint16_t cap) {
    m->call_id = ocw_r_u64(p);
    m->on = ocw_r_u8(p);
    m->by = ocw_r_u64(p);
    m->count = 0;
    m->consent = consent;
    r_u64s(p, &m->count, consent, cap);
    return r_done(p);
}

/* --- Attachment transfer (REQ-140/141, ARCH-69) ------------------------- */

ocw_result ocw_encode_upload_begin(ocw_wbuf *w, uint16_t version, const ocw_upload_begin *m) {
    size_t off = frame_begin(w, version, OCW_MSG_UPLOAD_BEGIN);
    ocw_w_u64(w, m->channel_id);
    ocw_w_idem(w, m->idem);
    ocw_w_str(w, m->filename);
    ocw_w_str(w, m->mime);
    ocw_w_u64(w, m->total_size);
    ocw_w_u8(w, m->media_kind);
    ocw_w_str(w, m->alt);
    return frame_end(w, off);
}

ocw_result ocw_encode_set_alt_text(ocw_wbuf *w, uint16_t version, const ocw_set_alt_text *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_ALT_TEXT);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_str(w, m->alt);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_alt_text(ocw_rbuf *p, ocw_set_alt_text *m) {
    m->attachment_id = ocw_r_u64(p);
    m->alt = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_alt_text(ocw_wbuf *w, uint16_t version, const ocw_alt_text *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ALT_TEXT);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_str(w, m->alt);
    return frame_end(w, off);
}

ocw_result ocw_decode_alt_text(ocw_rbuf *p, ocw_alt_text *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->attachment_id = ocw_r_u64(p);
    m->alt = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_upload_ready(ocw_wbuf *w, uint16_t version, const ocw_upload_ready *m) {
    size_t off = frame_begin(w, version, OCW_MSG_UPLOAD_READY);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u32(w, m->chunk_size);
    ocw_w_u32(w, m->window_bytes);
    return frame_end(w, off);
}

ocw_result ocw_encode_upload_chunk(ocw_wbuf *w, uint16_t version, const ocw_upload_chunk *m) {
    size_t off = frame_begin(w, version, OCW_MSG_UPLOAD_CHUNK);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u32(w, m->seq);
    ocw_w_bytes(w, m->data);
    return frame_end(w, off);
}

ocw_result ocw_encode_upload_ack(ocw_wbuf *w, uint16_t version, const ocw_upload_ack *m) {
    size_t off = frame_begin(w, version, OCW_MSG_UPLOAD_ACK);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u32(w, m->acked_through);
    return frame_end(w, off);
}

ocw_result ocw_encode_upload_end(ocw_wbuf *w, uint16_t version, const ocw_upload_end *m) {
    size_t off = frame_begin(w, version, OCW_MSG_UPLOAD_END);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_upload_ok(ocw_wbuf *w, uint16_t version, const ocw_upload_ok *m) {
    size_t off = frame_begin(w, version, OCW_MSG_UPLOAD_OK);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u64(w, m->size);
    ocw_w_bytes(w, m->sha256);
    return frame_end(w, off);
}

/* Read-aloud (ARCH-111). The voices are a short fixed list, so they ride as a
 * count and that many id/label pairs rather than a repeated-entry frame. */
ocw_result ocw_encode_tts_info(ocw_wbuf *w, uint16_t version, const ocw_tts_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_TTS_INFO);
    ocw_w_str(w, m->model_version);
    uint8_t n = m->count > OCW_TTS_VOICE_MAX ? OCW_TTS_VOICE_MAX : m->count;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) {
        ocw_w_str(w, m->voices[i].id);
        ocw_w_str(w, m->voices[i].label);
        ocw_w_str(w, m->voices[i].lang);
    }
    ocw_w_str(w, m->preview);
    return frame_end(w, off);
}

/* A count and that many names, like TTS_INFO's voices. The count is clamped on
 * the way out and a larger one refused on the way in: a malformed frame, not a
 * truncated list. */
ocw_result ocw_encode_capabilities(ocw_wbuf *w, uint16_t version, const ocw_capabilities *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CAPABILITIES);
    uint8_t n = m->count > OCW_CAP_MAX ? OCW_CAP_MAX : m->count;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) ocw_w_str(w, m->names[i]);
    return frame_end(w, off);
}

ocw_result ocw_encode_workspace_settings(ocw_wbuf *w, uint16_t version, const ocw_workspace_settings *m) {
    size_t off = frame_begin(w, version, OCW_MSG_WORKSPACE_SETTINGS);
    uint8_t n = m->count > OCW_WS_SETTINGS_MAX ? OCW_WS_SETTINGS_MAX : m->count;
    ocw_w_u8(w, n);
    for (uint8_t i = 0; i < n; i++) { ocw_w_str(w, m->keys[i]); ocw_w_str(w, m->values[i]); }
    return frame_end(w, off);
}

ocw_result ocw_encode_voice_preview_get(ocw_wbuf *w, uint16_t version, const ocw_voice_preview_get *m) {
    size_t off = frame_begin(w, version, OCW_MSG_VOICE_PREVIEW_GET);
    ocw_w_str(w, m->voice_id);
    ocw_w_u64(w, m->user_id);
    return frame_end(w, off);
}

/* Voice input (ARCH-112). */
ocw_result ocw_encode_stt_info(ocw_wbuf *w, uint16_t version, const ocw_stt_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_STT_INFO);
    ocw_w_str(w, m->model_version);
    ocw_w_str(w, m->lang);
    ocw_w_u32(w, m->max_segment_ms);
    return frame_end(w, off);
}

ocw_result ocw_encode_stt_begin(ocw_wbuf *w, uint16_t version, const ocw_stt_begin *m) {
    size_t off = frame_begin(w, version, OCW_MSG_STT_BEGIN);
    ocw_w_u32(w, m->segment_id);
    ocw_w_u8(w, m->mode);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->thread_root);
    ocw_w_idem(w, m->idem);
    ocw_w_u32(w, m->sample_count);
    return frame_end(w, off);
}

ocw_result ocw_encode_stt_chunk(ocw_wbuf *w, uint16_t version, const ocw_stt_chunk *m) {
    size_t off = frame_begin(w, version, OCW_MSG_STT_CHUNK);
    ocw_w_u32(w, m->segment_id);
    ocw_w_u32(w, m->seq);
    ocw_w_bytes(w, m->data);
    return frame_end(w, off);
}

ocw_result ocw_encode_stt_end(ocw_wbuf *w, uint16_t version, const ocw_stt_end *m) {
    size_t off = frame_begin(w, version, OCW_MSG_STT_END);
    ocw_w_u32(w, m->segment_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_stt_text(ocw_wbuf *w, uint16_t version, const ocw_stt_text *m) {
    size_t off = frame_begin(w, version, OCW_MSG_STT_TEXT);
    ocw_w_u32(w, m->segment_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_str(w, m->text);
    return frame_end(w, off);
}

ocw_result ocw_encode_audio_get(ocw_wbuf *w, uint16_t version, const ocw_audio_get *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUDIO_GET);
    ocw_w_u64(w, m->message_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_audio_info(ocw_wbuf *w, uint16_t version, const ocw_audio_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUDIO_INFO);
    ocw_w_u64(w, m->message_id);
    ocw_w_u32(w, m->duration_ms);
    ocw_w_u64(w, m->total_size);
    return frame_end(w, off);
}

ocw_result ocw_encode_audio_chunk(ocw_wbuf *w, uint16_t version, const ocw_audio_chunk *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUDIO_CHUNK);
    ocw_w_u64(w, m->message_id);
    ocw_w_u32(w, m->seq);
    ocw_w_bytes(w, m->data);
    return frame_end(w, off);
}

ocw_result ocw_encode_audio_end(ocw_wbuf *w, uint16_t version, const ocw_audio_end *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AUDIO_END);
    ocw_w_u64(w, m->message_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_export_get(ocw_wbuf *w, uint16_t version, const ocw_export_get *m) {
    size_t off = frame_begin(w, version, OCW_MSG_EXPORT_GET);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_export_info(ocw_wbuf *w, uint16_t version, const ocw_export_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_EXPORT_INFO);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u32(w, m->duration_ms);
    ocw_w_u64(w, m->total_size);
    return frame_end(w, off);
}

ocw_result ocw_encode_export_chunk(ocw_wbuf *w, uint16_t version, const ocw_export_chunk *m) {
    size_t off = frame_begin(w, version, OCW_MSG_EXPORT_CHUNK);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u32(w, m->seq);
    ocw_w_bytes(w, m->data);
    return frame_end(w, off);
}

ocw_result ocw_encode_export_end(ocw_wbuf *w, uint16_t version, const ocw_export_end *m) {
    size_t off = frame_begin(w, version, OCW_MSG_EXPORT_END);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_preview_begin(ocw_wbuf *w, uint16_t version, const ocw_preview_begin *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PREVIEW_BEGIN);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u8(w, m->rung);
    return frame_end(w, off);
}

ocw_result ocw_encode_preview_info(ocw_wbuf *w, uint16_t version, const ocw_preview_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PREVIEW_INFO);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u8(w, m->rung);
    ocw_w_u32(w, m->width);
    ocw_w_u32(w, m->height);
    ocw_w_str(w, m->mime);
    ocw_w_u64(w, m->total_size);
    return frame_end(w, off);
}

ocw_result ocw_encode_preview_page(ocw_wbuf *w, uint16_t version, const ocw_preview_page *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PREVIEW_PAGE);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u32(w, m->page);
    return frame_end(w, off);
}

ocw_result ocw_encode_preview_page_info(ocw_wbuf *w, uint16_t version, const ocw_preview_page_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PREVIEW_PAGE_INFO);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u32(w, m->page);
    ocw_w_u32(w, m->pages);
    ocw_w_u32(w, m->width);
    ocw_w_u32(w, m->height);
    ocw_w_str(w, m->mime);
    ocw_w_u64(w, m->total_size);
    return frame_end(w, off);
}

ocw_result ocw_encode_preview_chunk(ocw_wbuf *w, uint16_t version, const ocw_preview_chunk *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PREVIEW_CHUNK);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u8(w, m->rung);
    ocw_w_u32(w, m->seq);
    ocw_w_bytes(w, m->data);
    return frame_end(w, off);
}

ocw_result ocw_encode_preview_end(ocw_wbuf *w, uint16_t version, const ocw_preview_end *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PREVIEW_END);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u8(w, m->rung);
    return frame_end(w, off);
}

ocw_result ocw_encode_create_agent(ocw_wbuf *w, uint16_t version, const ocw_create_agent *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CREATE_AGENT);
    ocw_w_str(w, m->name);
    ocw_w_str(w, m->token_name);
    ocw_w_str(w, m->scopes);
    return frame_end(w, off);
}

ocw_result ocw_encode_agent_token(ocw_wbuf *w, uint16_t version, const ocw_agent_token *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AGENT_TOKEN);
    ocw_w_u64(w, m->agent_id);
    ocw_w_u64(w, m->token_id);
    ocw_w_str(w, m->token);
    ocw_w_str(w, m->scopes);
    return frame_end(w, off);
}

ocw_result ocw_encode_remove_agent(ocw_wbuf *w, uint16_t version, const ocw_remove_agent *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REMOVE_AGENT);
    ocw_w_u64(w, m->agent_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_mint_agent_token(ocw_wbuf *w, uint16_t version, const ocw_mint_agent_token *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MINT_AGENT_TOKEN);
    ocw_w_u64(w, m->agent_id);
    ocw_w_str(w, m->name);
    ocw_w_str(w, m->scopes);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_agent_tokens(ocw_wbuf *w, uint16_t version, const ocw_list_agent_tokens *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_AGENT_TOKENS);
    ocw_w_u64(w, m->agent_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_agent_token_list(ocw_wbuf *w, uint16_t version, const ocw_agent_token_list *m) {
    size_t off = frame_begin(w, version, OCW_MSG_AGENT_TOKEN_LIST);
    ocw_w_u64(w, m->agent_id);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        const ocw_agent_token_entry *e = &m->entries[i];
        ocw_w_u64(w, e->token_id);
        ocw_w_str(w, e->name);
        ocw_w_str(w, e->scopes);
        ocw_w_u64(w, e->created_by);
        ocw_w_u64(w, e->created_at_ms);
        ocw_w_u64(w, e->last_used_at_ms);
        ocw_w_str(w, e->last_used_from);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_revoke_agent_token(ocw_wbuf *w, uint16_t version, const ocw_revoke_agent_token *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REVOKE_AGENT_TOKEN);
    ocw_w_u64(w, m->agent_id);
    ocw_w_u64(w, m->token_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_connection_code(ocw_wbuf *w, uint16_t version, const ocw_connection_code *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CONNECTION_CODE);
    ocw_w_str(w, m->code);
    return frame_end(w, off);
}

ocw_result ocw_encode_connection_request(ocw_wbuf *w, uint16_t version, const ocw_connection_request *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CONNECTION_REQUEST);
    ocw_w_str(w, m->code);
    ocw_w_str(w, m->client_name);
    ocw_w_str(w, m->redirect_uri);
    return frame_end(w, off);
}

ocw_result ocw_encode_connection_decide(ocw_wbuf *w, uint16_t version, const ocw_connection_decide *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CONNECTION_DECIDE);
    ocw_w_str(w, m->code);
    ocw_w_u8(w, m->approve ? 1u : 0u);
    ocw_w_u32(w, m->lifetime_days);
    return frame_end(w, off);
}

ocw_result ocw_encode_connection_decided(ocw_wbuf *w, uint16_t version, const ocw_connection_decided *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CONNECTION_DECIDED);
    ocw_w_u8(w, m->approved ? 1u : 0u);
    ocw_w_str(w, m->client_name);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_connections(ocw_wbuf *w, uint16_t version, const ocw_list_connections *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_CONNECTIONS);
    ocw_w_u8(w, m->all ? 1u : 0u);
    return frame_end(w, off);
}

ocw_result ocw_encode_connection_list(ocw_wbuf *w, uint16_t version, const ocw_connection_list *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CONNECTION_LIST);
    ocw_w_u8(w, m->all ? 1u : 0u);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        const ocw_connection_entry *e = &m->entries[i];
        ocw_w_u64(w, e->connection_id);
        ocw_w_u64(w, e->user_id);
        ocw_w_str(w, e->user_name);
        ocw_w_str(w, e->client_name);
        ocw_w_u64(w, e->created_at_ms);
        ocw_w_u64(w, e->last_used_at_ms);
        ocw_w_u64(w, e->expires_at_ms);
        ocw_w_u32(w, e->lifetime_days);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_create_outgoing_webhook(ocw_wbuf *w, uint16_t version, const ocw_create_outgoing_webhook *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CREATE_OUTGOING_WEBHOOK);
    ocw_w_str(w, m->url);
    ocw_w_str(w, m->events);
    uint16_t n = m->n_channels > OCW_OUTWH_MAX_CHANNELS ? OCW_OUTWH_MAX_CHANNELS : m->n_channels;
    ocw_w_u16(w, n);
    for (uint16_t i = 0; i < n; i++) ocw_w_u64(w, m->channels[i]);
    return frame_end(w, off);
}

ocw_result ocw_encode_sync(ocw_wbuf *w, uint16_t version, const ocw_sync *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SYNC);
    ocw_w_u64(w, m->token);
    return frame_end(w, off);
}

ocw_result ocw_encode_sync_done(ocw_wbuf *w, uint16_t version, const ocw_sync *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SYNC_DONE);
    ocw_w_u64(w, m->token);
    return frame_end(w, off);
}

ocw_result ocw_decode_sync(ocw_rbuf *p, ocw_sync *m) {
    m->token = ocw_r_u64(p);
    return r_done(p);
}

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
ocw_result ocw_encode_clock_advance_harness(ocw_wbuf *w, uint16_t version, const ocw_clock_advance_harness *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CLOCK_ADVANCE);
    ocw_w_u64(w, m->token);
    ocw_w_u64(w, m->ms);
    return frame_end(w, off);
}

ocw_result ocw_encode_clock_advance_done_harness(ocw_wbuf *w, uint16_t version, const ocw_sync *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CLOCK_ADVANCE_DONE);
    ocw_w_u64(w, m->token);
    return frame_end(w, off);
}

ocw_result ocw_decode_clock_advance_harness(ocw_rbuf *p, ocw_clock_advance_harness *m) {
    m->token = ocw_r_u64(p);
    m->ms = ocw_r_u64(p);
    return r_done(p);
}
#endif

ocw_result ocw_encode_release_notes_get(ocw_wbuf *w, uint16_t version, const ocw_release_notes_get *m) {
    size_t off = frame_begin(w, version, OCW_MSG_RELEASE_NOTES_GET);
    ocw_w_str(w, m->build_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_release_notes(ocw_wbuf *w, uint16_t version, const ocw_release_notes *m) {
    if (m->body.len > OCW_RELEASE_NOTES_MAX) return OCW_E_TOO_LARGE;
    size_t off = frame_begin(w, version, OCW_MSG_RELEASE_NOTES);
    ocw_w_str(w, m->build_id);
    ocw_w_u16(w, m->status);
    ocw_w_bytes(w, m->body);
    return frame_end(w, off);
}

ocw_result ocw_encode_outgoing_webhook_secret(ocw_wbuf *w, uint16_t version, const ocw_outgoing_webhook_secret *m) {
    size_t off = frame_begin(w, version, OCW_MSG_OUTGOING_WEBHOOK_SECRET);
    ocw_w_u64(w, m->webhook_id);
    ocw_w_str(w, m->secret);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_outgoing_webhooks(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_OUTGOING_WEBHOOKS);
    return frame_end(w, off);
}

ocw_result ocw_encode_outgoing_webhook_list(ocw_wbuf *w, uint16_t version, const ocw_outgoing_webhook_list *m) {
    size_t off = frame_begin(w, version, OCW_MSG_OUTGOING_WEBHOOK_LIST);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        const ocw_outgoing_webhook_entry *e = &m->entries[i];
        ocw_w_u64(w, e->webhook_id);
        ocw_w_str(w, e->url);
        ocw_w_str(w, e->events);
        ocw_w_u8(w, e->enabled);
        ocw_w_str(w, e->disabled_reason);
        ocw_w_u64(w, e->created_by);
        ocw_w_u64(w, e->created_at_ms);
        uint16_t n = e->n_channels > OCW_OUTWH_MAX_CHANNELS ? OCW_OUTWH_MAX_CHANNELS : e->n_channels;
        ocw_w_u16(w, n);
        for (uint16_t k = 0; k < n; k++) ocw_w_u64(w, e->channels[k]);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_revoke_connection(ocw_wbuf *w, uint16_t version, const ocw_revoke_connection *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REVOKE_CONNECTION);
    ocw_w_u64(w, m->connection_id);
    ocw_w_u8(w, m->all ? 1u : 0u);
    return frame_end(w, off);
}

ocw_result ocw_encode_set_outgoing_webhook(ocw_wbuf *w, uint16_t version, const ocw_set_outgoing_webhook *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_OUTGOING_WEBHOOK);
    ocw_w_u64(w, m->webhook_id);
    ocw_w_u8(w, m->enabled);
    return frame_end(w, off);
}

ocw_result ocw_encode_delete_outgoing_webhook(ocw_wbuf *w, uint16_t version, const ocw_delete_outgoing_webhook *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DELETE_OUTGOING_WEBHOOK);
    ocw_w_u64(w, m->webhook_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_download_begin(ocw_wbuf *w, uint16_t version, const ocw_download_begin *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DOWNLOAD_BEGIN);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_download_info(ocw_wbuf *w, uint16_t version, const ocw_download_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DOWNLOAD_INFO);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_str(w, m->filename);
    ocw_w_str(w, m->mime);
    ocw_w_u64(w, m->total_size);
    ocw_w_bytes(w, m->sha256);
    return frame_end(w, off);
}

ocw_result ocw_encode_download_chunk(ocw_wbuf *w, uint16_t version, const ocw_download_chunk *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DOWNLOAD_CHUNK);
    ocw_w_u64(w, m->attachment_id);
    ocw_w_u32(w, m->seq);
    ocw_w_bytes(w, m->data);
    return frame_end(w, off);
}

ocw_result ocw_encode_download_end(ocw_wbuf *w, uint16_t version, const ocw_download_end *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DOWNLOAD_END);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_transfer_cancel(ocw_wbuf *w, uint16_t version, const ocw_transfer_cancel *m) {
    size_t off = frame_begin(w, version, OCW_MSG_TRANSFER_CANCEL);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_join_channel(ocw_wbuf *w, uint16_t version, const ocw_channel_ref *m) {
    size_t off = frame_begin(w, version, OCW_MSG_JOIN_CHANNEL);
    ocw_w_u64(w, m->channel_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_leave_channel(ocw_wbuf *w, uint16_t version, const ocw_channel_ref *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LEAVE_CHANNEL);
    ocw_w_u64(w, m->channel_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_channel_visited(ocw_wbuf *w, uint16_t version, const ocw_channel_ref *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CHANNEL_VISITED);
    ocw_w_u64(w, m->channel_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_invite_to_channel(ocw_wbuf *w, uint16_t version, const ocw_channel_member_op *m) {
    size_t off = frame_begin(w, version, OCW_MSG_INVITE_TO_CHANNEL);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->user_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_remove_from_channel(ocw_wbuf *w, uint16_t version, const ocw_channel_member_op *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REMOVE_FROM_CHANNEL);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->user_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_list_users(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_USERS);
    return frame_end(w, off);
}

ocw_result ocw_encode_user_list(ocw_wbuf *w, uint16_t version, const ocw_user_list *m) {
    size_t off = frame_begin(w, version, OCW_MSG_USER_LIST);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->entries[i].user_id);
        ocw_w_u8(w, m->entries[i].role);
        ocw_w_u8(w, m->entries[i].disabled);
        ocw_w_str(w, m->entries[i].email);
        ocw_w_str(w, m->entries[i].display_name);
        ocw_w_u64(w, m->entries[i].avatar_id);      /* 0 = none */
        ocw_w_str(w, m->entries[i].title);          /* REQ-240/289 */
        ocw_w_str(w, m->entries[i].timezone);
        ocw_w_str(w, m->entries[i].status_emoji);   /* REQ-241 */
        ocw_w_str(w, m->entries[i].status_text);
        ocw_w_str(w, m->entries[i].full_name);      /* REQ-240/289 */
        ocw_w_str(w, m->entries[i].pronouns);
        ocw_w_str(w, m->entries[i].voice_id);       /* REQ-292 */
        ocw_w_u8(w, m->entries[i].flags);           /* OCW_USER_SYSTEM */
        ocw_w_u64(w, m->entries[i].ooo_start);      /* REQ-122, as stored */
        ocw_w_u64(w, m->entries[i].ooo_end);
        ocw_w_str(w, m->entries[i].ooo_message);
        ocw_w_u64(w, m->entries[i].last_seen);      /* 69: an admin's to see */
        ocw_w_str(w, m->entries[i].pronunciation);   /* 86 */
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_set_out_of_office(ocw_wbuf *w, uint16_t version, const ocw_set_out_of_office *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_OUT_OF_OFFICE);
    ocw_w_u64(w, m->start_ms);
    ocw_w_u64(w, m->end_ms);
    ocw_w_str(w, m->message);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_out_of_office(ocw_rbuf *p, ocw_set_out_of_office *m) {
    m->start_ms = ocw_r_u64(p);
    m->end_ms   = ocw_r_u64(p);
    m->message  = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_set_role(ocw_wbuf *w, uint16_t version, const ocw_set_role *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_ROLE);
    ocw_w_u64(w, m->user_id);
    ocw_w_u8(w, m->role);
    return frame_end(w, off);
}

ocw_result ocw_encode_invite_user(ocw_wbuf *w, uint16_t version, const ocw_invite_user *m) {
    size_t off = frame_begin(w, version, OCW_MSG_INVITE_USER);
    ocw_w_u8(w, m->role);
    ocw_w_str(w, m->email);
    ocw_w_u16(w, m->uses);
    return frame_end(w, off);
}

ocw_result ocw_encode_remove_user(ocw_wbuf *w, uint16_t version, const ocw_remove_user *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REMOVE_USER);
    ocw_w_u64(w, m->user_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_reset_credential(ocw_wbuf *w, uint16_t version, const ocw_reset_credential *m) {
    size_t off = frame_begin(w, version, OCW_MSG_RESET_CREDENTIAL);
    ocw_w_u64(w, m->user_id);
    ocw_w_u8(w, m->clear_factors);
    return frame_end(w, off);
}

ocw_result ocw_encode_credential_reset(ocw_wbuf *w, uint16_t version, const ocw_credential_reset *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CREDENTIAL_RESET);
    ocw_w_u64(w, m->user_id);
    ocw_w_str(w, m->token);
    return frame_end(w, off);
}

ocw_result ocw_encode_enable_user(ocw_wbuf *w, uint16_t version, const ocw_enable_user *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ENABLE_USER);
    ocw_w_u64(w, m->user_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_get_profile(ocw_wbuf *w, uint16_t version, const ocw_get_profile *m) {
    size_t off = frame_begin(w, version, OCW_MSG_GET_PROFILE);
    ocw_w_u64(w, m->user_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_revoke_session(ocw_wbuf *w, uint16_t version, const ocw_revoke_session *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REVOKE_SESSION);
    ocw_w_u64(w, m->session_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_set_email(ocw_wbuf *w, uint16_t version, const ocw_set_email *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_EMAIL);
    ocw_w_str(w, m->email);
    return frame_end(w, off);
}

ocw_result ocw_encode_user_updated(ocw_wbuf *w, uint16_t version, const ocw_user_updated *m) {
    size_t off = frame_begin(w, version, OCW_MSG_USER_UPDATED);
    ocw_w_u64(w, m->user_id);
    ocw_w_u8(w, m->role);
    ocw_w_u8(w, m->disabled);
    return frame_end(w, off);
}

ocw_result ocw_encode_invite_created(ocw_wbuf *w, uint16_t version, const ocw_invite_created *m) {
    size_t off = frame_begin(w, version, OCW_MSG_INVITE_CREATED);
    ocw_w_bytes(w, m->token);
    ocw_w_u8(w, m->role);
    ocw_w_u64(w, m->expires_at);
    ocw_w_u16(w, m->uses);
    return frame_end(w, off);
}

ocw_result ocw_encode_set_display_name(ocw_wbuf *w, uint16_t version, const ocw_set_display_name *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_DISPLAY_NAME);
    ocw_w_str(w, m->name);
    return frame_end(w, off);
}

ocw_result ocw_encode_profile_updated(ocw_wbuf *w, uint16_t version, const ocw_profile_updated *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PROFILE_UPDATED);
    ocw_w_u64(w, m->user_id);
    ocw_w_str(w, m->display_name);
    return frame_end(w, off);
}

ocw_result ocw_encode_search(ocw_wbuf *w, uint16_t version, const ocw_search *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SEARCH);
    ocw_w_str(w, m->query);
    ocw_w_u16(w, m->limit);
    /* 39 fields. A layout change, hence protocol 3. */
    ocw_w_u64(w, m->before_id);
    ocw_w_str(w, m->from_name);
    ocw_w_str(w, m->in_channel);
    ocw_w_u8(w, m->has_mask);
    ocw_w_u64(w, m->after_ms);
    ocw_w_u64(w, m->before_ms);
    ocw_w_u8(w, m->sort);                            /* 28 */
    ocw_w_u64(w, (uint64_t)m->cursor_rank);
    ocw_w_u64(w, m->channel_id);                     /* 53 */
    return frame_end(w, off);
}

ocw_result ocw_encode_search_results(ocw_wbuf *w, uint16_t version, const ocw_search_results *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SEARCH_RESULTS);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->entries[i].message_id);
        ocw_w_u64(w, m->entries[i].channel_id);
        ocw_w_u64(w, m->entries[i].author_id);
        ocw_w_u64(w, m->entries[i].server_time);
        ocw_w_str(w, m->entries[i].snippet);
        ocw_w_u8(w, m->entries[i].action);
        ocw_w_u64(w, (uint64_t)m->entries[i].rank);  /* 28 */
        ocw_w_u64(w, m->entries[i].call_id);         /* a transcript's hit (CALLS.md §1) */
        ocw_w_u64(w, m->entries[i].line_id);
    }
    ocw_w_u8(w, m->truncated);   /* 1 if more matches exist past the cap */
    return frame_end(w, off);
}

ocw_result ocw_encode_history_request(ocw_wbuf *w, uint16_t version, const ocw_history_request *m) {
    size_t off = frame_begin(w, version, OCW_MSG_HISTORY_REQUEST);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->before_message_id);
    ocw_w_u16(w, m->limit);
    return frame_end(w, off);
}

ocw_result ocw_decode_history_request(ocw_rbuf *p, ocw_history_request *m) {
    m->channel_id        = ocw_r_u64(p);
    m->before_message_id = ocw_r_u64(p);
    m->limit             = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_encode_backfill_request(ocw_wbuf *w, uint16_t version, const ocw_backfill_request *m) {
    size_t off = frame_begin(w, version, OCW_MSG_BACKFILL_REQUEST);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->cursors[i].channel_id);
        ocw_w_u64(w, m->cursors[i].after_message_id);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_backfill_done(ocw_wbuf *w, uint16_t version, const ocw_backfill_done *m) {
    size_t off = frame_begin(w, version, OCW_MSG_BACKFILL_DONE);
    ocw_w_u64(w, m->high_water);
    ocw_w_u8(w, m->more);   /* 1 if the replay hit the per-response cap */
    return frame_end(w, off);
}

ocw_result ocw_encode_error(ocw_wbuf *w, uint16_t version, const ocw_error *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ERROR);
    ocw_w_u16(w, m->code);
    ocw_w_u8(w, m->fatal);
    ocw_w_bytes(w, m->context);
    ocw_w_str(w, m->message);
    return frame_end(w, off);
}

/* --- Decoders ----------------------------------------------------------- */

ocw_result ocw_decode_hello(ocw_rbuf *p, ocw_hello *m) {
    m->min_version = ocw_r_u16(p);
    m->max_version = ocw_r_u16(p);
    m->client_info = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_welcome(ocw_rbuf *p, ocw_welcome *m) {
    m->chosen_version = ocw_r_u16(p);
    m->server_time = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_reject(ocw_rbuf *p, ocw_reject *m) {
    m->code = ocw_r_u16(p);
    m->message = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_auth_challenge(ocw_rbuf *p, ocw_auth_challenge *m) {
    memset(m, 0, sizeof *m);
    uint8_t n = ocw_r_u8(p);
    if (n > OCW_MAX_SOURCES) return OCW_E_MALFORMED;
    m->n_sources = n;
    for (uint8_t i = 0; i < n; i++) {
        m->sources[i].id = ocw_r_str(p);
        m->sources[i].kind = ocw_r_u8(p);
        m->sources[i].label = ocw_r_str(p);
    }
    return r_done(p);
}

ocw_result ocw_decode_auth_begin(ocw_rbuf *p, ocw_auth_begin *m) {
    m->source = ocw_r_str(p);
    m->redirect_uri = ocw_r_str(p);
    m->challenge = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_auth_redirect(ocw_rbuf *p, ocw_auth_redirect *m) {
    m->authorize_url = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_auth_device_begin(ocw_rbuf *p, ocw_auth_device_begin *m) {
    m->source = ocw_r_str(p);
    m->challenge = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_auth_device(ocw_rbuf *p, ocw_auth_device *m) {
    m->device_code = ocw_r_str(p);
    m->user_code = ocw_r_str(p);
    m->verification_path = ocw_r_str(p);
    m->interval_s = ocw_r_u16(p);
    m->expires_in_s = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_decode_auth_device_poll(ocw_rbuf *p, ocw_auth_device_poll *m) {
    m->device_code = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_auth_device_token(ocw_rbuf *p, ocw_auth_device_token *m) {
    m->token = ocw_r_lstr(p);
    return r_done(p);
}

ocw_result ocw_decode_auth_continue(ocw_rbuf *p, ocw_auth_continue *m) {
    m->step = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_auth(ocw_rbuf *p, ocw_auth *m) {
    m->method = ocw_r_u8(p);
    m->source = ocw_r_str(p);
    m->credential = ocw_r_lstr(p);
    m->proof = ocw_r_str(p);
    m->state = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_auth_ok(ocw_rbuf *p, ocw_auth_ok *m) {
    m->user_id = ocw_r_u64(p);
    m->role = ocw_r_u8(p);
    m->session_expiry = ocw_r_u64(p);
    m->session_token = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_workspace_info(ocw_rbuf *p, ocw_workspace_info *m) {
    m->deployment_mode = ocw_r_u8(p);
    m->max_users = ocw_r_u32(p);
    m->workspace_name = ocw_r_str(p);
    m->call_max = ocw_r_u8(p);
    m->mode = ocw_r_u8(p);
    m->max_video_size = ocw_r_u64(p);
    m->audience = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_workspace_address(ocw_rbuf *p, ocw_workspace_address *m) {
    m->address = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_server_build(ocw_rbuf *p, ocw_server_build *m) {
    m->build = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_logout(ocw_rbuf *p, ocw_logout *m) {
    m->scope = ocw_r_u8(p);
    m->session_token = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_send(ocw_rbuf *p, ocw_send *m) {
    m->channel_id = ocw_r_u64(p);
    ocw_r_idem(p, m->idem);
    m->body = ocw_r_lstr(p);
    m->src_channel = ocw_r_u64(p);
    m->src_message = ocw_r_u64(p);
    /* Optional trailing attachment-id list (REQ-140): present only if bytes
     * remain after the body. Absent -> zero attachments (original layout). */
    m->n_attach = 0;
    if (!p->underflow && p->pos < p->len) {
        uint16_t n = ocw_r_u16(p);
        if (n > OCW_MAX_ATTACH) return OCW_E_MALFORMED;
        for (uint16_t i = 0; i < n && !p->underflow; i++) m->attach_ids[i] = ocw_r_u64(p);
        m->n_attach = n;
    }
    return r_done(p);
}

ocw_result ocw_decode_send_ack(ocw_rbuf *p, ocw_send_ack *m) {
    ocw_r_idem(p, m->idem);
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->server_time = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_broadcast(ocw_rbuf *p, ocw_broadcast *m) {
    m->message_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->author_id = ocw_r_u64(p);
    m->server_time = ocw_r_u64(p);
    m->kind = ocw_r_u8(p);
    if (m->kind > OCW_MSG_KIND_CALL) return OCW_E_MALFORMED;   /* a kind this version does not define */
    m->broadcast_stored = ocw_r_u8(p);
    if (m->broadcast_stored > 1) return OCW_E_MALFORMED;   /* a flag, nothing else */
    m->parent_id = ocw_r_u64(p);
    m->call_id = ocw_r_u64(p);
    m->via = ocw_r_str(p);
    m->author_icon = ocw_r_str(p);
    if (m->author_icon.len > OCW_AUTHOR_ICON_MAX) return OCW_E_MALFORMED;
    m->body = ocw_r_lstr(p);
    /* Optional trailing block: attachment list, then an optional author name. */
    m->n_attach = 0;
    m->author_name = (ocw_slice){ NULL, 0 };
    if (!p->underflow && p->pos < p->len) {
        uint16_t n = ocw_r_u16(p);
        if (n > OCW_MAX_ATTACH) return OCW_E_MALFORMED;
        for (uint16_t i = 0; i < n && !p->underflow; i++) {
            if (r_attach_entry(p, &m->attach[i]) != OCW_OK) return OCW_E_MALFORMED;
        }
        m->n_attach = n;
        if (!p->underflow && p->pos < p->len) m->author_name = ocw_r_str(p);
    }
    return r_done(p);
}

ocw_result ocw_decode_client_ack(ocw_rbuf *p, ocw_client_ack *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_read_cursor(ocw_rbuf *p, ocw_read_cursor *m) {
    m->channel_id = ocw_r_u64(p);
    m->user_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_edit(ocw_rbuf *p, ocw_edit *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->body = ocw_r_lstr(p);
    return r_done(p);
}

ocw_result ocw_decode_delete(ocw_rbuf *p, ocw_delete *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_msg_edited(ocw_rbuf *p, ocw_msg_edited *m) {
    m->message_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->author_id = ocw_r_u64(p);
    m->edited_at = ocw_r_u64(p);
    m->body = ocw_r_lstr(p);
    return r_done(p);
}

ocw_result ocw_decode_msg_deleted(ocw_rbuf *p, ocw_msg_deleted *m) {
    m->message_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->author_id = ocw_r_u64(p);
    m->deleted_by = ocw_r_u64(p);
    m->deleted_at = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_react(ocw_rbuf *p, ocw_react *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->emoji = ocw_r_str(p);
    m->op = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_reaction_updated(ocw_rbuf *p, ocw_reaction_updated *m) {
    m->message_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->user_id = ocw_r_u64(p);
    m->emoji = ocw_r_str(p);
    m->op = ocw_r_u8(p);
    m->count = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_pin(ocw_rbuf *p, ocw_pin *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->op = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_pin_updated(ocw_rbuf *p, ocw_pin_updated *m) {
    m->message_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->user_id = ocw_r_u64(p);
    m->op = ocw_r_u8(p);
    m->pinned_at = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_unfurl(ocw_rbuf *p, ocw_unfurl *m) {
    m->message_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->url = ocw_r_str(p);
    m->title = ocw_r_str(p);
    m->descr = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_attach_media_set(ocw_rbuf *p, ocw_attach_media_set *m) {
    m->attachment_id = ocw_r_u64(p);
    m->media_kind    = ocw_r_u8(p);
    m->title.ptr = m->language.ptr = m->text.ptr = NULL;
    m->title.len = m->language.len = m->text.len = 0;
    m->transcript_id = 0; m->transcript.ptr = NULL; m->transcript.len = 0;
    if (m->media_kind == OCW_MEDIA_SNIPPET) {
        m->duration_ms = 0; m->width = m->height = 0; m->poster_id = 0;
        m->title    = ocw_r_str(p);
        m->language = ocw_r_str(p);
        m->text     = ocw_r_str(p);
        if (m->title.len > OCW_SNIPPET_TITLE_MAX || m->language.len > OCW_SNIPPET_LANG_MAX ||
            m->text.len > OCW_SNIPPET_INDEX_MAX) return OCW_E_MALFORMED;
        return r_done(p);
    }
    if (m->media_kind == OCW_MEDIA_AUDIO_CLIP) {
        m->duration_ms = ocw_r_u32(p);
        m->width = m->height = 0; m->poster_id = 0;
        return r_done(p);
    }
    m->duration_ms   = ocw_r_u32(p);
    m->width         = ocw_r_u16(p);
    m->height        = ocw_r_u16(p);
    m->poster_id     = ocw_r_u64(p);
    m->transcript_id = ocw_r_u64(p);
    m->transcript    = ocw_r_str(p);
    if (m->transcript.len > OCW_TRANSCRIPT_MAX) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_decode_attach_media_ok(ocw_rbuf *p, ocw_attach_media_ok *m) {
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_forward(ocw_rbuf *p, ocw_forward *m) {
    m->message_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->src_channel = ocw_r_u64(p);
    m->src_message = ocw_r_u64(p);
    m->src_author = ocw_r_u64(p);
    m->src_excerpt = ocw_r_str(p);
    m->n_attach = ocw_r_u16(p);
    m->src_attach_name = ocw_r_str(p);
    m->src_action = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_action(ocw_rbuf *p, ocw_action *m) {
    m->message_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->actor_id = ocw_r_u64(p);
    m->actor_name = ocw_r_str(p);
    m->text_start = ocw_r_u32(p);
    m->text_len = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_post_poll(ocw_rbuf *p, ocw_post_poll *m) {
    memset(m, 0, sizeof *m);
    m->channel_id = ocw_r_u64(p);
    ocw_r_idem(p, m->idem);
    m->parent_id = ocw_r_u64(p);
    m->question = ocw_r_lstr(p);
    m->flags = ocw_r_u8(p);
    m->close_at_ms = ocw_r_u64(p);
    uint8_t n = ocw_r_u8(p);
    if (n > OCW_POLL_MAX_OPTIONS) return OCW_E_MALFORMED;
    m->n_options = n;
    for (uint8_t i = 0; i < n; i++) m->options[i] = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_vote(ocw_rbuf *p, ocw_vote *m) {
    memset(m, 0, sizeof *m);
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    uint8_t n = ocw_r_u8(p);
    if (n > OCW_POLL_MAX_OPTIONS) return OCW_E_MALFORMED;
    m->count = n;
    for (uint8_t i = 0; i < n; i++) m->picks[i] = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_poll(ocw_rbuf *p, ocw_poll_msg *m) {
    memset(m, 0, sizeof *m);
    m->message_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->flags = ocw_r_u8(p);
    m->close_at_ms = ocw_r_u64(p);
    m->voters = ocw_r_u32(p);
    m->mine = ocw_r_u16(p);
    uint8_t n = ocw_r_u8(p);
    if (n > OCW_POLL_MAX_OPTIONS) return OCW_E_MALFORMED;
    m->n_options = n;
    for (uint8_t i = 0; i < n; i++) {
        m->options[i].label = ocw_r_str(p);
        m->options[i].count = ocw_r_u32(p);
    }
    return r_done(p);
}

ocw_result ocw_decode_edit_poll(ocw_rbuf *p, ocw_edit_poll *m) {
    memset(m, 0, sizeof *m);
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->flags = ocw_r_u8(p);
    m->close_at_ms = ocw_r_u64(p);
    uint8_t n = ocw_r_u8(p);
    if (n > OCW_POLL_MAX_OPTIONS) return OCW_E_MALFORMED;
    m->n_options = n;
    for (uint8_t i = 0; i < n; i++) m->options[i] = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_todo_add(ocw_rbuf *p, ocw_todo_add *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->name = ocw_r_str(p);
    m->description = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_todo_mark(ocw_rbuf *p, ocw_todo_mark *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->task = ocw_r_u16(p);
    m->done = ocw_r_u8(p);
    if (m->done > 1) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_decode_todo_rename(ocw_rbuf *p, ocw_todo_rename *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->title = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_todo(ocw_rbuf *p, ocw_todo_msg *m) {
    memset(m, 0, sizeof *m);
    m->message_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->author_id = ocw_r_u64(p);
    m->title = ocw_r_str(p);
    m->total = ocw_r_u16(p);
    m->first = ocw_r_u16(p);
    uint8_t n = ocw_r_u8(p);
    if (n > OCW_TODO_CHUNK || m->total > OCW_TODO_MAX_TASKS || (uint32_t)m->first + n > m->total)
        return OCW_E_MALFORMED;
    m->n = n;
    for (uint8_t i = 0; i < n; i++) {
        ocw_todo_task *t = &m->tasks[i];
        t->name = ocw_r_str(p);
        t->description = ocw_r_str(p);
        t->done = ocw_r_u8(p);
        t->done_by = ocw_r_u64(p);
        t->done_at_ms = ocw_r_u64(p);
        if (t->done > 1) return OCW_E_MALFORMED;
    }
    return r_done(p);
}

ocw_result ocw_decode_list_poll_voters(ocw_rbuf *p, ocw_list_poll_voters *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_poll_voters(ocw_rbuf *p, ocw_poll_voter *voters, uint16_t cap,
                                uint16_t *out_count, uint64_t *out_message_id) {
    *out_message_id = ocw_r_u64(p);
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        uint8_t opt = ocw_r_u8(p);
        uint64_t uid = ocw_r_u64(p);
        if (i < cap) { voters[i].option = opt; voters[i].user_id = uid; }
    }
    return r_done(p);
}

ocw_result ocw_decode_summarize(ocw_rbuf *p, ocw_summarize *m) {
    m->req_id = ocw_r_u32(p);
    m->channel_id = ocw_r_u64(p);
    m->scope = ocw_r_u8(p);
    m->start_ms = ocw_r_u64(p);
    m->end_ms = ocw_r_u64(p);
    m->thread_root = ocw_r_u64(p);
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_summary(ocw_rbuf *p, ocw_summary *m) {
    m->req_id = ocw_r_u32(p);
    m->status = ocw_r_u8(p);
    m->summary_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->start_ms = ocw_r_u64(p);
    m->end_ms = ocw_r_u64(p);
    m->version = ocw_r_str(p);
    m->body = ocw_r_lstr(p);
    return r_done(p);
}

ocw_result ocw_decode_summary_queued(ocw_rbuf *p, ocw_summary_queued *m) {
    m->req_id = ocw_r_u32(p);
    m->position = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_decode_summary_req(ocw_rbuf *p, ocw_summary_req *m) {
    m->req_id = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_summary_ready(ocw_rbuf *p, ocw_summary_ready *m) {
    m->notice_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->scope = ocw_r_u8(p);
    m->status = ocw_r_u8(p);
    m->start_ms = ocw_r_u64(p);
    m->end_ms = ocw_r_u64(p);
    m->made_at_ms = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_summary_open(ocw_rbuf *p, ocw_summary_open *m) {
    m->req_id = ocw_r_u32(p);
    m->notice_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_summary_dismiss(ocw_rbuf *p, ocw_summary_dismiss *m) {
    m->notice_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_list_pins(ocw_rbuf *p, ocw_list_pins *m) {
    m->channel_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_pinned_msg(ocw_rbuf *p, ocw_pinned_msg *m) {
    m->message_id  = ocw_r_u64(p);
    m->channel_id  = ocw_r_u64(p);
    m->author_id   = ocw_r_u64(p);
    m->server_time = ocw_r_u64(p);
    m->pinned_by   = ocw_r_u64(p);
    m->pinned_at   = ocw_r_u64(p);
    m->body        = ocw_r_str(p);
    m->attach_name = ocw_r_str(p);
    m->action      = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_pins(ocw_rbuf *p, ocw_pins *m) {
    m->channel_id = ocw_r_u64(p);
    m->count = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_list_members(ocw_rbuf *p, ocw_list_members *m) {
    m->channel_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_member_entry(ocw_rbuf *p, ocw_member_entry *m) {
    m->channel_id = ocw_r_u64(p);
    m->user_id    = ocw_r_u64(p);
    m->role       = ocw_r_u8(p);
    m->joined_at  = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_mention_unresolved(ocw_rbuf *p, ocw_mention_unresolved *m) {
    memset(m, 0, sizeof *m);
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->can_add    = ocw_r_u8(p);
    m->is_private = ocw_r_u8(p);
    uint16_t n    = ocw_r_u16(p);
    /* Read every entry the sender wrote even past our cap, or the remaining
     * bytes are misread as the next frame — the parser must consume exactly what
     * was framed regardless of what we can store. */
    for (uint16_t i = 0; i < n; i++) {
        uint64_t uid = ocw_r_u64(p);
        ocw_slice nm  = ocw_r_str(p);
        if (i >= OCW_UNRESOLVED_MAX) continue;
        m->who[i].user_id = uid;
        size_t len = nm.len < OCW_MAX_DISPLAY_NAME ? nm.len : OCW_MAX_DISPLAY_NAME;
        if (nm.ptr && len) memcpy(m->who[i].name, nm.ptr, len);
        m->who[i].name[len] = '\0';
        m->count = (uint16_t)(i + 1);
    }
    return r_done(p);
}

ocw_result ocw_decode_members(ocw_rbuf *p, ocw_members *m) {
    m->channel_id = ocw_r_u64(p);
    m->count      = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_list_files(ocw_rbuf *p, ocw_list_files *m) {
    m->channel_id = ocw_r_u64(p);
    m->before_ms  = ocw_r_u64(p);
    m->before_id  = ocw_r_u64(p);
    m->name       = ocw_r_str(p);
    if (m->name.len > OCW_MAX_FILE_SEARCH) return OCW_E_MALFORMED;
    m->folder_id  = ocw_r_u64(p);
    m->uploader_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_set_file_folder(ocw_rbuf *p, ocw_set_file_folder *m) {
    m->op        = ocw_r_u8(p);
    m->folder_id = ocw_r_u64(p);
    m->name      = ocw_r_str(p);
    m->position  = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_decode_file_folder_item(ocw_rbuf *p, ocw_file_folder_item *m) {
    m->op            = ocw_r_u8(p);
    m->folder_id     = ocw_r_u64(p);
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_file_folders(ocw_rbuf *p, ocw_file_folder_entry *out, uint16_t cap, uint16_t *n) {
    return ocw_decode_file_folders_starred(p, out, cap, n, NULL, OCW_MAX_FOLDER_FILES, NULL);
}

ocw_result ocw_decode_file_folders_starred(ocw_rbuf *p, ocw_file_folder_entry *out, uint16_t cap, uint16_t *n,
                                           uint64_t *starred, uint16_t scap, uint16_t *n_starred) {
    uint16_t k = ocw_r_u16(p);
    if (k > OCW_MAX_FOLDER_ROWS || k > cap) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < k; i++) {
        out[i].folder_id = ocw_r_u64(p);
        out[i].name      = ocw_r_str(p);
        out[i].position  = ocw_r_u16(p);
        out[i].count     = ocw_r_u16(p);
        out[i].kind      = ocw_r_u8(p);
    }
    uint16_t ns = ocw_r_u16(p);
    if (ns > OCW_MAX_FOLDER_FILES || ns > scap) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < ns; i++) { uint64_t id = ocw_r_u64(p); if (starred) starred[i] = id; }
    if (n_starred) *n_starred = ns;
    *n = k;
    return r_done(p);
}

ocw_result ocw_decode_list_channel_feeds(ocw_rbuf *p, ocw_list_channel_feeds *m) {
    m->channel_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_set_channel_feed(ocw_rbuf *p, ocw_set_channel_feed *m) {
    m->op         = ocw_r_u8(p);
    m->channel_id = ocw_r_u64(p);
    m->feed_id    = ocw_r_u64(p);
    m->url        = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_channel_feeds(ocw_rbuf *p, uint64_t *channel_id, ocw_channel_feed_entry *out, uint16_t cap, uint16_t *n) {
    *channel_id = ocw_r_u64(p);
    uint16_t k = ocw_r_u16(p);
    if (k > OCW_MAX_CHANNEL_FEEDS || k > cap) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < k; i++) {
        out[i].feed_id    = ocw_r_u64(p);
        out[i].url        = ocw_r_str(p);
        out[i].title      = ocw_r_str(p);
        out[i].added_by   = ocw_r_u64(p);
        out[i].paused     = ocw_r_u8(p);
        out[i].last_ok_ms = ocw_r_u64(p);
    }
    *n = k;
    return r_done(p);
}

ocw_result ocw_decode_invitee_joined(ocw_rbuf *p, ocw_invitee_joined *m) {
    m->user_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_sidebar_suggestions(ocw_rbuf *p, ocw_sidebar_suggestions *m) {
    m->n = ocw_r_u8(p);
    if (m->n > OCW_MAX_SUGGESTIONS) return OCW_E_MALFORMED;
    for (uint8_t i = 0; i < m->n; i++) {
        m->items[i].kind = ocw_r_u8(p);
        m->items[i].n = ocw_r_u16(p);
        if (m->items[i].n > OCW_MAX_SUGGEST_CHANNELS) return OCW_E_MALFORMED;
        for (uint16_t k = 0; k < m->items[i].n; k++) m->items[i].ids[k] = ocw_r_u64(p);
    }
    return r_done(p);
}

ocw_result ocw_encode_mail_address(ocw_wbuf *w, uint16_t version, const ocw_mail_address *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MAIL_ADDRESS);
    ocw_w_u8(w, m->op);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->policy);
    ocw_w_str(w, m->allow);
    return frame_end(w, off);
}
ocw_result ocw_decode_mail_address(ocw_rbuf *p, ocw_mail_address *m) {
    m->op = ocw_r_u8(p);
    m->channel_id = ocw_r_u64(p);
    m->policy = ocw_r_u8(p);
    m->allow = ocw_r_str(p);
    if (!p->underflow && (m->op > OCW_MAIL_OFF || m->allow.len > OCW_MAIL_ALLOW_MAX)) return OCW_E_MALFORMED;
    return r_done(p);
}
ocw_result ocw_encode_mail_address_info(ocw_wbuf *w, uint16_t version, const ocw_mail_address_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MAIL_ADDRESS_INFO);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->sources);
    ocw_w_u8(w, m->on);
    ocw_w_u8(w, m->policy);
    ocw_w_str(w, m->address);
    ocw_w_str(w, m->allow);
    return frame_end(w, off);
}
ocw_result ocw_decode_mail_address_info(ocw_rbuf *p, ocw_mail_address_info *m) {
    m->channel_id = ocw_r_u64(p);
    m->sources = ocw_r_u8(p);
    m->on = ocw_r_u8(p);
    m->policy = ocw_r_u8(p);
    m->address = ocw_r_str(p);
    m->allow = ocw_r_str(p);
    return r_done(p);
}
ocw_result ocw_encode_open_email_conversation(ocw_wbuf *w, uint16_t version, ocw_slice address) {
    size_t off = frame_begin(w, version, OCW_MSG_OPEN_EMAIL_CONVERSATION);
    ocw_w_str(w, address);
    return frame_end(w, off);
}
ocw_result ocw_decode_open_email_conversation(ocw_rbuf *p, ocw_slice *address) {
    *address = ocw_r_str(p);
    return r_done(p);
}
ocw_result ocw_decode_email_prefs(ocw_rbuf *p, ocw_email_prefs *m) {
    m->levels      = ocw_r_u8(p);
    m->mentions    = ocw_r_u8(p);
    m->delay_min   = ocw_r_u16(p);
    m->digest      = ocw_r_u8(p);
    m->digest_days = ocw_r_u8(p);
    m->digest_min  = ocw_r_u16(p);
    m->new_signin  = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_file_access(ocw_rbuf *p, ocw_file_access *m) {
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_file_access_info(ocw_rbuf *p, ocw_file_access_info *m) {
    m->attachment_id = ocw_r_u64(p);
    m->channel_id    = ocw_r_u64(p);
    m->kind          = ocw_r_u8(p);
    m->name          = ocw_r_str(p);
    m->members       = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_file_entry(ocw_rbuf *p, ocw_file_entry *m) {
    m->attachment_id = ocw_r_u64(p);
    m->channel_id    = ocw_r_u64(p);
    m->message_id    = ocw_r_u64(p);
    m->uploader_id   = ocw_r_u64(p);
    m->size          = ocw_r_u64(p);
    m->created_at    = ocw_r_u64(p);
    m->reclaimed     = ocw_r_u8(p);
    m->filename      = ocw_r_str(p);
    m->mime          = ocw_r_str(p);
    m->media_kind    = ocw_r_u8(p);
    m->duration_ms   = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_files(ocw_rbuf *p, ocw_files *m) {
    m->channel_id = ocw_r_u64(p);
    m->count      = ocw_r_u32(p);
    m->more       = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_list_reactions(ocw_rbuf *p, ocw_list_reactions *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_reactions(ocw_rbuf *p, ocw_reaction_entry *entries, uint16_t cap,
                              uint16_t *out_count, uint64_t *out_message_id) {
    *out_message_id = ocw_r_u64(p);
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_slice emoji = ocw_r_str(p);
        uint64_t uid = ocw_r_u64(p);
        if (i < cap) { entries[i].emoji = emoji; entries[i].user_id = uid; }
    }
    return r_done(p);
}

ocw_result ocw_decode_send_reply(ocw_rbuf *p, ocw_send_reply *m) {
    m->channel_id = ocw_r_u64(p);
    ocw_r_idem(p, m->idem);
    m->parent_id = ocw_r_u64(p);
    m->also_channel = ocw_r_u8(p);
    if (m->also_channel > 1) return OCW_E_MALFORMED;      /* a flag, nothing else */
    m->body = ocw_r_lstr(p);
    m->n_attach = 0;
    if (!p->underflow && p->pos < p->len) {
        uint16_t n = ocw_r_u16(p);
        if (n > OCW_MAX_ATTACH) return OCW_E_MALFORMED;
        for (uint16_t i = 0; i < n && !p->underflow; i++) m->attach_ids[i] = ocw_r_u64(p);
        m->n_attach = n;
    }
    return r_done(p);
}

ocw_result ocw_decode_thread_reply(ocw_rbuf *p, ocw_thread_reply *m) {
    m->message_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->parent_id = ocw_r_u64(p);
    m->author_id = ocw_r_u64(p);
    m->server_time = ocw_r_u64(p);
    m->reply_count = ocw_r_u32(p);
    m->participant = ocw_r_u8(p);
    m->broadcast_stored = ocw_r_u8(p);
    if (m->broadcast_stored > 1) return OCW_E_MALFORMED;   /* a flag, nothing else */
    m->also_channel = ocw_r_u8(p);
    if (m->also_channel > 1) return OCW_E_MALFORMED;
    m->kind = ocw_r_u8(p);
    m->call_id = ocw_r_u64(p);
    m->via = ocw_r_str(p);
    m->author_name = ocw_r_str(p);
    m->author_icon = ocw_r_str(p);
    if (m->author_icon.len > OCW_AUTHOR_ICON_MAX) return OCW_E_MALFORMED;
    m->body = ocw_r_lstr(p);
    m->n_attach = 0;
    if (!p->underflow && p->pos < p->len) {
        uint16_t n = ocw_r_u16(p);
        if (n > OCW_MAX_ATTACH) return OCW_E_MALFORMED;
        for (uint16_t i = 0; i < n && !p->underflow; i++) {
            if (r_attach_entry(p, &m->attach[i]) != OCW_OK) return OCW_E_MALFORMED;
        }
        m->n_attach = n;
    }
    return r_done(p);
}

ocw_result ocw_decode_list_thread(ocw_rbuf *p, ocw_list_thread *m) {
    m->channel_id = ocw_r_u64(p);
    m->parent_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_thread(ocw_rbuf *p, ocw_thread *m) {
    m->parent_id = ocw_r_u64(p);
    m->count = ocw_r_u32(p);
    m->truncated = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_thread_meta(ocw_rbuf *p, ocw_thread_meta *m) {
    m->message_id = ocw_r_u64(p);
    m->reply_count = ocw_r_u32(p);
    m->last_reply_at = ocw_r_u64(p);
    m->n_repliers = ocw_r_u8(p);
    if (m->n_repliers > OCW_THREAD_REPLIERS_MAX) return OCW_E_MALFORMED;
    for (uint8_t i = 0; i < m->n_repliers; i++) m->repliers[i] = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_create_channel(ocw_rbuf *p, ocw_create_channel *m) {
    m->name = ocw_r_str(p);
    m->is_public = ocw_r_u8(p);
    m->topic = ocw_r_str(p);
    m->description = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_update_channel(ocw_rbuf *p, ocw_update_channel *m) {
    m->channel_id = ocw_r_u64(p);
    m->op         = ocw_r_u8(p);
    m->value      = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_save_item(ocw_rbuf *p, ocw_save_item *m) {
    m->message_id = ocw_r_u64(p); m->op = ocw_r_u8(p); m->remind_at_ms = ocw_r_u64(p);
    return r_done(p);
}
ocw_result ocw_decode_saved_updated(ocw_rbuf *p, ocw_saved_updated *m) {
    m->message_id = ocw_r_u64(p); m->op = ocw_r_u8(p); m->saved_at = ocw_r_u64(p);
    m->remind_at_ms = ocw_r_u64(p);
    m->done_at_ms = ocw_r_u64(p);
    return r_done(p);
}
ocw_result ocw_decode_saved_msg(ocw_rbuf *p, ocw_saved_msg *m) {
    m->message_id = ocw_r_u64(p); m->channel_id = ocw_r_u64(p); m->author_id = ocw_r_u64(p);
    m->server_time = ocw_r_u64(p); m->saved_at = ocw_r_u64(p);
    m->body = ocw_r_str(p); m->attach_name = ocw_r_str(p);
    m->action = ocw_r_u8(p);
    m->remind_at_ms = ocw_r_u64(p);
    m->done_at_ms = ocw_r_u64(p);
    return r_done(p);
}
ocw_result ocw_decode_set_todo(ocw_rbuf *p, ocw_set_todo *m) {
    m->op = ocw_r_u8(p); m->id = ocw_r_u64(p); m->text = ocw_r_str(p);
    m->due_ms = ocw_r_u64(p); m->remind_at_ms = ocw_r_u64(p);
    if (m->text.len > OCW_TODO_TEXT_MAX) return OCW_E_MALFORMED;
    return r_done(p);
}
ocw_result ocw_decode_todo_item(ocw_rbuf *p, ocw_todo_item *m) {
    m->id = ocw_r_u64(p); m->text = ocw_r_str(p); m->due_ms = ocw_r_u64(p); m->remind_at_ms = ocw_r_u64(p);
    m->done_at_ms = ocw_r_u64(p); m->created_at_ms = ocw_r_u64(p); m->deleted = ocw_r_u8(p);
    if (m->text.len > OCW_TODO_TEXT_MAX) return OCW_E_MALFORMED;
    return r_done(p);
}
ocw_result ocw_decode_todos(ocw_rbuf *p, uint32_t *count) {
    *count = ocw_r_u32(p);
    return r_done(p);
}
ocw_result ocw_decode_saved(ocw_rbuf *p, ocw_saved *m) {
    m->count = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_set_collapsed(ocw_rbuf *p, ocw_set_collapsed *m) {
    m->message_id = ocw_r_u64(p);
    m->on = ocw_r_u8(p);
    return r_done(p);
}
ocw_result ocw_decode_activity_entry(ocw_rbuf *p, ocw_activity_entry *m) {
    m->kind = ocw_r_u8(p); m->message_id = ocw_r_u64(p); m->channel_id = ocw_r_u64(p);
    m->actor_id = ocw_r_u64(p); m->at = ocw_r_u64(p); m->text = ocw_r_str(p);
    m->action = ocw_r_u8(p);
    return r_done(p);
}
ocw_result ocw_decode_activity(ocw_rbuf *p, ocw_activity *m) {
    m->count = ocw_r_u32(p); m->seen_at = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_history_around(ocw_rbuf *p, ocw_history_around *m) {
    m->channel_id = ocw_r_u64(p); m->message_id = ocw_r_u64(p); m->limit = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_decode_find_at_time(ocw_rbuf *p, ocw_find_at_time *m) {
    m->channel_id = ocw_r_u64(p); m->parent_id = ocw_r_u64(p); m->at_ms = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_found_at_time(ocw_rbuf *p, ocw_found_at_time *m) {
    m->channel_id = ocw_r_u64(p); m->parent_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p); m->server_time = ocw_r_u64(p);
    m->exact = ocw_r_u8(p);
    if (m->exact > 1) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_decode_channel_info(ocw_rbuf *p, ocw_channel_info *m) {
    m->channel_id = ocw_r_u64(p);
    m->kind = ocw_r_u8(p);
    m->name = ocw_r_str(p);
    m->is_public = ocw_r_u8(p);
    m->joined = ocw_r_u8(p);
    m->created_at = ocw_r_u64(p);
    m->peer_id  = ocw_r_u64(p);
    m->topic    = ocw_r_str(p);
    m->archived = ocw_r_u8(p);
    m->n_peers  = ocw_r_u16(p);
    if (m->n_peers > OCW_MAX_GROUP_DM + 1) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < m->n_peers; i++) m->peers[i] = ocw_r_u64(p);
    m->e2e = ocw_r_u8(p);
    m->creator_id = ocw_r_u64(p);
    m->n_managers = ocw_r_u16(p);
    if (m->n_managers > OCW_MAX_CHANNEL_MANAGERS) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < m->n_managers; i++) m->managers[i] = ocw_r_u64(p);
    m->post_policy = ocw_r_u8(p);
    m->call_policy = ocw_r_u8(p);
    m->hidden_tabs = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_list_channels(ocw_rbuf *p) {
    return r_done(p);   /* empty payload */
}

ocw_result ocw_decode_channel_list(ocw_rbuf *p, ocw_channel_list_entry *entries,
                                 uint16_t cap, uint16_t *out_count) {
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        uint64_t id = ocw_r_u64(p);
        ocw_slice name = ocw_r_str(p);
        uint8_t is_public = ocw_r_u8(p);
        uint8_t joined = ocw_r_u8(p);
        uint8_t kind = ocw_r_u8(p);
        uint64_t last_at = ocw_r_u64(p);
        uint32_t unread = ocw_r_u32(p);
        uint64_t peer = ocw_r_u64(p);
        ocw_slice topic = ocw_r_str(p);
        uint8_t archived = ocw_r_u8(p);
        uint64_t created = ocw_r_u64(p);
        ocw_slice prev = ocw_r_str(p);
        uint64_t prev_a = ocw_r_u64(p);
        uint8_t prev_act = ocw_r_u8(p);
        uint16_t np = ocw_r_u16(p);
        if (np > OCW_MAX_GROUP_DM + 1) return OCW_E_MALFORMED;
        uint64_t peers[OCW_MAX_GROUP_DM + 1];
        for (uint16_t k = 0; k < np; k++) peers[k] = ocw_r_u64(p);
        uint8_t e2e = ocw_r_u8(p);
        uint64_t visit = ocw_r_u64(p);
        uint8_t may_leave = ocw_r_u8(p);
        uint8_t post_policy = ocw_r_u8(p);
        uint8_t closed = ocw_r_u8(p);
        uint8_t call_policy = ocw_r_u8(p);
        uint32_t member_count = ocw_r_u32(p);
        uint8_t hidden_tabs = ocw_r_u8(p);
        if (i < cap) {
            entries[i].member_count = member_count;
            entries[i].hidden_tabs = hidden_tabs;
            entries[i].e2e = e2e;
            entries[i].last_visit = visit;
            entries[i].may_leave = may_leave;
            entries[i].post_policy = post_policy;
            entries[i].closed = closed;
            entries[i].call_policy = call_policy;
            entries[i].n_peers = np;
            for (uint16_t k = 0; k < np; k++) entries[i].peers[k] = peers[k];
            entries[i].channel_id = id;
            entries[i].name = name;
            entries[i].is_public = is_public;
            entries[i].joined = joined;
            entries[i].kind = kind;
            entries[i].last_message_at = last_at;
            entries[i].unread = unread;
            entries[i].peer_id = peer;
            entries[i].topic = topic;
            entries[i].archived = archived;
            entries[i].created_at = created;
            entries[i].preview = prev;
            entries[i].preview_author = prev_a;
            entries[i].preview_action = prev_act;
        }
    }
    return r_done(p);
}

ocw_result ocw_decode_get_channel_description(ocw_rbuf *p, ocw_get_channel_description *m) {
    m->channel_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_channel_description(ocw_rbuf *p, ocw_channel_description *m) {
    m->channel_id  = ocw_r_u64(p);
    m->description = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_open_dm(ocw_rbuf *p, ocw_open_dm *m) {
    m->user_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_create_webhook(ocw_rbuf *p, ocw_create_webhook *m) {
    m->channel_id = ocw_r_u64(p);
    m->label = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_webhook_info(ocw_rbuf *p, ocw_webhook_info *m) {
    m->webhook_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->token = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_list_webhooks(ocw_rbuf *p, ocw_list_webhooks *m) {
    m->channel_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_webhook_list(ocw_rbuf *p, ocw_webhook_list_entry *entries,
                                 uint16_t cap, uint16_t *out_count) {
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        uint64_t wid = ocw_r_u64(p);
        uint64_t cid = ocw_r_u64(p);
        ocw_slice label = ocw_r_str(p);
        uint8_t disabled = ocw_r_u8(p);
        if (i < cap) {
            entries[i].webhook_id = wid;
            entries[i].channel_id = cid;
            entries[i].label = label;
            entries[i].disabled = disabled;
        }
    }
    return r_done(p);
}

ocw_result ocw_decode_delete_webhook(ocw_rbuf *p, ocw_delete_webhook *m) {
    m->webhook_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_webhook_deleted(ocw_rbuf *p, ocw_webhook_deleted *m) {
    m->webhook_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_set_presence(ocw_rbuf *p, ocw_set_presence *m) {
    m->status = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_presence_update(ocw_rbuf *p, ocw_presence_update *m) {
    m->user_id = ocw_r_u64(p);
    m->status = ocw_r_u8(p);
    m->dnd = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_typing(ocw_rbuf *p, ocw_typing *m) {
    m->channel_id = ocw_r_u64(p);
    m->thread_root = ocw_r_u64(p);   /* REQ-121: 0 is the main scroll */
    return r_done(p);
}

ocw_result ocw_decode_typing_update(ocw_rbuf *p, ocw_typing_update *m) {
    m->channel_id = ocw_r_u64(p);
    m->user_id = ocw_r_u64(p);
    m->thread_root = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_upload_begin(ocw_rbuf *p, ocw_upload_begin *m) {
    m->channel_id = ocw_r_u64(p);
    ocw_r_idem(p, m->idem);
    m->filename = ocw_r_str(p);
    m->mime = ocw_r_str(p);
    m->total_size = ocw_r_u64(p);
    m->media_kind = ocw_r_u8(p);
    m->alt = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_upload_ready(ocw_rbuf *p, ocw_upload_ready *m) {
    m->attachment_id = ocw_r_u64(p);
    m->chunk_size = ocw_r_u32(p);
    m->window_bytes = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_upload_chunk(ocw_rbuf *p, ocw_upload_chunk *m) {
    m->attachment_id = ocw_r_u64(p);
    m->seq = ocw_r_u32(p);
    m->data = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_upload_ack(ocw_rbuf *p, ocw_upload_ack *m) {
    m->attachment_id = ocw_r_u64(p);
    m->acked_through = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_upload_end(ocw_rbuf *p, ocw_upload_end *m) {
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_upload_ok(ocw_rbuf *p, ocw_upload_ok *m) {
    m->attachment_id = ocw_r_u64(p);
    m->size = ocw_r_u64(p);
    m->sha256 = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_tts_info(ocw_rbuf *p, ocw_tts_info *m) {
    memset(m, 0, sizeof *m);
    m->model_version = ocw_r_str(p);
    uint8_t n = ocw_r_u8(p);
    if (n > OCW_TTS_VOICE_MAX) return OCW_E_MALFORMED;
    m->count = n;
    for (uint8_t i = 0; i < n; i++) {
        m->voices[i].id = ocw_r_str(p);
        m->voices[i].label = ocw_r_str(p);
        m->voices[i].lang = ocw_r_str(p);
    }
    m->preview = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_capabilities(ocw_rbuf *p, ocw_capabilities *m) {
    memset(m, 0, sizeof *m);
    uint8_t n = ocw_r_u8(p);
    if (n > OCW_CAP_MAX) return OCW_E_MALFORMED;
    m->count = n;
    for (uint8_t i = 0; i < n; i++) m->names[i] = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_read_receipts(ocw_wbuf *w, uint16_t version, const ocw_read_receipts *m) {
    size_t off = frame_begin(w, version, OCW_MSG_READ_RECEIPTS);
    ocw_w_u8(w, m->share);
    return frame_end(w, off);
}

ocw_result ocw_decode_read_receipts(ocw_rbuf *p, ocw_read_receipts *m) {
    m->share = ocw_r_u8(p);
    if (m->share > OCW_RECEIPTS_ASK) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_decode_workspace_settings(ocw_rbuf *p, ocw_workspace_settings *m) {
    memset(m, 0, sizeof *m);
    uint8_t n = ocw_r_u8(p);
    if (n > OCW_WS_SETTINGS_MAX) return OCW_E_MALFORMED;
    m->count = n;
    for (uint8_t i = 0; i < n; i++) { m->keys[i] = ocw_r_str(p); m->values[i] = ocw_r_str(p); }
    return r_done(p);
}

ocw_result ocw_decode_voice_preview_get(ocw_rbuf *p, ocw_voice_preview_get *m) {
    m->voice_id = ocw_r_str(p);
    m->user_id  = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_stt_info(ocw_rbuf *p, ocw_stt_info *m) {
    m->model_version = ocw_r_str(p);
    m->lang = ocw_r_str(p);
    m->max_segment_ms = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_stt_begin(ocw_rbuf *p, ocw_stt_begin *m) {
    m->segment_id = ocw_r_u32(p);
    m->mode = ocw_r_u8(p);
    m->channel_id = ocw_r_u64(p);
    m->thread_root = ocw_r_u64(p);
    ocw_r_idem(p, m->idem);
    m->sample_count = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_stt_chunk(ocw_rbuf *p, ocw_stt_chunk *m) {
    m->segment_id = ocw_r_u32(p);
    m->seq = ocw_r_u32(p);
    m->data = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_stt_end(ocw_rbuf *p, ocw_stt_end *m) {
    m->segment_id = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_stt_text(ocw_rbuf *p, ocw_stt_text *m) {
    m->segment_id = ocw_r_u32(p);
    m->message_id = ocw_r_u64(p);
    m->text = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_audio_get(ocw_rbuf *p, ocw_audio_get *m) {
    m->message_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_audio_info(ocw_rbuf *p, ocw_audio_info *m) {
    m->message_id = ocw_r_u64(p);
    m->duration_ms = ocw_r_u32(p);
    m->total_size = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_audio_chunk(ocw_rbuf *p, ocw_audio_chunk *m) {
    m->message_id = ocw_r_u64(p);
    m->seq = ocw_r_u32(p);
    m->data = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_audio_end(ocw_rbuf *p, ocw_audio_end *m) {
    m->message_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_export_get(ocw_rbuf *p, ocw_export_get *m) {
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_export_info(ocw_rbuf *p, ocw_export_info *m) {
    m->attachment_id = ocw_r_u64(p);
    m->duration_ms = ocw_r_u32(p);
    m->total_size = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_export_chunk(ocw_rbuf *p, ocw_export_chunk *m) {
    m->attachment_id = ocw_r_u64(p);
    m->seq = ocw_r_u32(p);
    m->data = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_export_end(ocw_rbuf *p, ocw_export_end *m) {
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_preview_begin(ocw_rbuf *p, ocw_preview_begin *m) {
    m->attachment_id = ocw_r_u64(p);
    m->rung = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_preview_info(ocw_rbuf *p, ocw_preview_info *m) {
    m->attachment_id = ocw_r_u64(p);
    m->rung = ocw_r_u8(p);
    m->width = ocw_r_u32(p);
    m->height = ocw_r_u32(p);
    m->mime = ocw_r_str(p);
    m->total_size = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_preview_page(ocw_rbuf *p, ocw_preview_page *m) {
    m->attachment_id = ocw_r_u64(p);
    m->page = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_preview_page_info(ocw_rbuf *p, ocw_preview_page_info *m) {
    m->attachment_id = ocw_r_u64(p);
    m->page = ocw_r_u32(p);
    m->pages = ocw_r_u32(p);
    m->width = ocw_r_u32(p);
    m->height = ocw_r_u32(p);
    m->mime = ocw_r_str(p);
    m->total_size = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_preview_chunk(ocw_rbuf *p, ocw_preview_chunk *m) {
    m->attachment_id = ocw_r_u64(p);
    m->rung = ocw_r_u8(p);
    m->seq = ocw_r_u32(p);
    m->data = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_preview_end(ocw_rbuf *p, ocw_preview_end *m) {
    m->attachment_id = ocw_r_u64(p);
    m->rung = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_create_agent(ocw_rbuf *p, ocw_create_agent *m) {
    m->name = ocw_r_str(p);
    m->token_name = ocw_r_str(p);
    m->scopes = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_agent_token(ocw_rbuf *p, ocw_agent_token *m) {
    m->agent_id = ocw_r_u64(p);
    m->token_id = ocw_r_u64(p);
    m->token = ocw_r_str(p);
    m->scopes = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_remove_agent(ocw_rbuf *p, ocw_remove_agent *m) {
    m->agent_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_mint_agent_token(ocw_rbuf *p, ocw_mint_agent_token *m) {
    m->agent_id = ocw_r_u64(p);
    m->name = ocw_r_str(p);
    m->scopes = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_list_agent_tokens(ocw_rbuf *p, ocw_list_agent_tokens *m) {
    m->agent_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_agent_token_list(ocw_rbuf *p, uint64_t *agent_id, ocw_agent_token_entry *entries, uint16_t cap,
                                     uint16_t *out_count) {
    *agent_id = ocw_r_u64(p);
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_agent_token_entry e;
        e.token_id = ocw_r_u64(p);
        e.name = ocw_r_str(p);
        e.scopes = ocw_r_str(p);
        e.created_by = ocw_r_u64(p);
        e.created_at_ms = ocw_r_u64(p);
        e.last_used_at_ms = ocw_r_u64(p);
        e.last_used_from = ocw_r_str(p);
        if (i < cap) entries[i] = e;
    }
    return r_done(p);
}

ocw_result ocw_decode_revoke_agent_token(ocw_rbuf *p, ocw_revoke_agent_token *m) {
    m->agent_id = ocw_r_u64(p);
    m->token_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_connection_code(ocw_rbuf *p, ocw_connection_code *m) {
    m->code = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_connection_request(ocw_rbuf *p, ocw_connection_request *m) {
    m->code = ocw_r_str(p);
    m->client_name = ocw_r_str(p);
    m->redirect_uri = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_connection_decide(ocw_rbuf *p, ocw_connection_decide *m) {
    m->code = ocw_r_str(p);
    m->approve = ocw_r_u8(p);
    if (m->approve > 1) return OCW_E_MALFORMED;
    m->lifetime_days = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_decode_connection_decided(ocw_rbuf *p, ocw_connection_decided *m) {
    m->approved = ocw_r_u8(p);
    if (m->approved > 1) return OCW_E_MALFORMED;
    m->client_name = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_list_connections(ocw_rbuf *p, ocw_list_connections *m) {
    m->all = ocw_r_u8(p);
    if (m->all > 1) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_decode_connection_list(ocw_rbuf *p, uint8_t *all, ocw_connection_entry *entries, uint16_t cap,
                                    uint16_t *out_count) {
    *all = ocw_r_u8(p);
    if (*all > 1) return OCW_E_MALFORMED;
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_connection_entry e;
        e.connection_id = ocw_r_u64(p);
        e.user_id = ocw_r_u64(p);
        e.user_name = ocw_r_str(p);
        e.client_name = ocw_r_str(p);
        e.created_at_ms = ocw_r_u64(p);
        e.last_used_at_ms = ocw_r_u64(p);
        e.expires_at_ms = ocw_r_u64(p);
        e.lifetime_days = ocw_r_u32(p);
        if (i < cap) entries[i] = e;
    }
    return r_done(p);
}

ocw_result ocw_decode_create_outgoing_webhook(ocw_rbuf *p, ocw_create_outgoing_webhook *m) {
    m->url = ocw_r_str(p);
    m->events = ocw_r_str(p);
    m->n_channels = ocw_r_u16(p);
    if (m->n_channels > OCW_OUTWH_MAX_CHANNELS) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < m->n_channels; i++) m->channels[i] = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_release_notes_get(ocw_rbuf *p, ocw_release_notes_get *m) {
    m->build_id = ocw_r_str(p);
    if (m->build_id.len == 0 || m->build_id.len > OCW_BUILD_ID_MAX) return OCW_E_MALFORMED;
    for (size_t i = 0; i < m->build_id.len; i++) {
        uint8_t ch = m->build_id.ptr[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
              ch == '.' || ch == '-' || ch == '_'))
            return OCW_E_MALFORMED;
    }
    return r_done(p);
}

ocw_result ocw_decode_release_notes(ocw_rbuf *p, ocw_release_notes *m) {
    m->build_id = ocw_r_str(p);
    m->status = ocw_r_u16(p);
    m->body = ocw_r_bytes(p);
    if (m->body.len > OCW_RELEASE_NOTES_MAX) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_decode_outgoing_webhook_secret(ocw_rbuf *p, ocw_outgoing_webhook_secret *m) {
    m->webhook_id = ocw_r_u64(p);
    m->secret = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_outgoing_webhook_list(ocw_rbuf *p, ocw_outgoing_webhook_entry *entries, uint16_t cap,
                                          uint16_t *out_count) {
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_outgoing_webhook_entry e;
        e.webhook_id = ocw_r_u64(p);
        e.url = ocw_r_str(p);
        e.events = ocw_r_str(p);
        e.enabled = ocw_r_u8(p);
        e.disabled_reason = ocw_r_str(p);
        e.created_by = ocw_r_u64(p);
        e.created_at_ms = ocw_r_u64(p);
        e.n_channels = ocw_r_u16(p);
        if (e.n_channels > OCW_OUTWH_MAX_CHANNELS) return OCW_E_MALFORMED;
        for (uint16_t k = 0; k < e.n_channels; k++) e.channels[k] = ocw_r_u64(p);
        if (i < cap) entries[i] = e;
    }
    return r_done(p);
}

ocw_result ocw_decode_revoke_connection(ocw_rbuf *p, ocw_revoke_connection *m) {
    m->connection_id = ocw_r_u64(p);
    m->all = ocw_r_u8(p);
    if (m->all > 1) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_decode_set_outgoing_webhook(ocw_rbuf *p, ocw_set_outgoing_webhook *m) {
    m->webhook_id = ocw_r_u64(p);
    m->enabled = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_delete_outgoing_webhook(ocw_rbuf *p, ocw_delete_outgoing_webhook *m) {
    m->webhook_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_download_begin(ocw_rbuf *p, ocw_download_begin *m) {
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_download_info(ocw_rbuf *p, ocw_download_info *m) {
    m->attachment_id = ocw_r_u64(p);
    m->filename = ocw_r_str(p);
    m->mime = ocw_r_str(p);
    m->total_size = ocw_r_u64(p);
    m->sha256 = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_download_chunk(ocw_rbuf *p, ocw_download_chunk *m) {
    m->attachment_id = ocw_r_u64(p);
    m->seq = ocw_r_u32(p);
    m->data = ocw_r_bytes(p);
    return r_done(p);
}

ocw_result ocw_decode_download_end(ocw_rbuf *p, ocw_download_end *m) {
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_transfer_cancel(ocw_rbuf *p, ocw_transfer_cancel *m) {
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_join_channel(ocw_rbuf *p, ocw_channel_ref *m) {
    m->channel_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_leave_channel(ocw_rbuf *p, ocw_channel_ref *m) {
    m->channel_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_channel_visited(ocw_rbuf *p, ocw_channel_ref *m) {
    m->channel_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_get_message_versions(ocw_wbuf *w, uint16_t version, const ocw_get_message_versions *m) {
    size_t off = frame_begin(w, version, OCW_MSG_GET_MESSAGE_VERSIONS);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_get_message_versions(ocw_rbuf *p, ocw_get_message_versions *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_message_versions(ocw_wbuf *w, uint16_t version, const ocw_message_versions *m) {
    if (m->count > OCW_MAX_MESSAGE_VERSIONS) return OCW_E_OVERFLOW;
    size_t off = frame_begin(w, version, OCW_MSG_MESSAGE_VERSIONS);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->versions[i].replaced_at);
        ocw_w_str(w, m->versions[i].body);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_list_deleted_files(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_DELETED_FILES);
    return frame_end(w, off);
}

ocw_result ocw_decode_list_deleted_files(ocw_rbuf *p) {
    return r_done(p);   /* empty payload */
}

ocw_result ocw_encode_deleted_files(ocw_wbuf *w, uint16_t version, const ocw_deleted_files *m) {
    if (m->count > OCW_MAX_DELETED_FILES) return OCW_E_OVERFLOW;
    size_t off = frame_begin(w, version, OCW_MSG_DELETED_FILES);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        const ocw_deleted_file *f = &m->files[i];
        ocw_w_u64(w, f->attachment_id);
        ocw_w_u64(w, f->channel_id);
        ocw_w_str(w, f->filename);
        ocw_w_u64(w, f->size);
        ocw_w_u64(w, f->deleted_at);
        ocw_w_u64(w, f->deleted_by);
        ocw_w_u64(w, f->uploader_id);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_set_reminder(ocw_wbuf *w, uint16_t version, const ocw_set_reminder *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_REMINDER);
    ocw_w_u64(w, m->reminder_id);
    ocw_w_u8(w, m->op);
    ocw_w_u64(w, m->target_user_id);
    ocw_w_u64(w, m->target_channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->at_ms);
    ocw_w_u8(w, m->repeat);
    ocw_w_str(w, m->text);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_reminder(ocw_rbuf *p, ocw_set_reminder *m) {
    m->reminder_id = ocw_r_u64(p);
    m->op = ocw_r_u8(p);
    m->target_user_id = ocw_r_u64(p);
    m->target_channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->at_ms = ocw_r_u64(p);
    m->repeat = ocw_r_u8(p);
    m->text = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_reminders(ocw_wbuf *w, uint16_t version, const ocw_reminders *m) {
    if (m->count > OCW_MAX_REMINDERS) return OCW_E_OVERFLOW;
    size_t off = frame_begin(w, version, OCW_MSG_REMINDERS);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        const ocw_reminder_entry *e = &m->entries[i];
        ocw_w_u64(w, e->reminder_id);
        ocw_w_u64(w, e->target_user_id);
        ocw_w_u64(w, e->target_channel_id);
        ocw_w_u64(w, e->message_id);
        ocw_w_u64(w, e->next_at_ms);
        ocw_w_u8(w, e->repeat);
        ocw_w_str(w, e->text);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_set_linkifier(ocw_wbuf *w, uint16_t version, const ocw_set_linkifier *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_LINKIFIER);
    ocw_w_u64(w, m->linkifier_id);
    ocw_w_u8(w, m->op);
    ocw_w_u16(w, m->position);
    ocw_w_str(w, m->pattern);
    ocw_w_str(w, m->address);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_linkifier(ocw_rbuf *p, ocw_set_linkifier *m) {
    m->linkifier_id = ocw_r_u64(p);
    m->op = ocw_r_u8(p);
    m->position = ocw_r_u16(p);
    m->pattern = ocw_r_str(p);
    m->address = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_linkifiers(ocw_wbuf *w, uint16_t version, const ocw_linkifiers *m) {
    if (m->count > OCW_MAX_LINKIFIERS) return OCW_E_OVERFLOW;
    size_t off = frame_begin(w, version, OCW_MSG_LINKIFIERS);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->entries[i].linkifier_id);
        ocw_w_u16(w, m->entries[i].position);
        ocw_w_str(w, m->entries[i].pattern);
        ocw_w_str(w, m->entries[i].address);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_message_versions(ocw_rbuf *p, ocw_message_versions *m, ocw_message_version *out, uint16_t cap) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->count = ocw_r_u16(p);
    if (m->count > OCW_MAX_MESSAGE_VERSIONS || m->count > cap) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < m->count && !p->underflow; i++) {
        out[i].replaced_at = ocw_r_u64(p);
        out[i].body = ocw_r_str(p);
    }
    m->versions = out;
    return r_done(p);
}

ocw_result ocw_decode_reminders(ocw_rbuf *p, ocw_reminder_entry *out, uint16_t cap, uint16_t *count) {
    uint16_t n = ocw_r_u16(p);
    if (n > OCW_MAX_REMINDERS || n > cap) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < n && !p->underflow; i++) {
        out[i].reminder_id = ocw_r_u64(p);
        out[i].target_user_id = ocw_r_u64(p);
        out[i].target_channel_id = ocw_r_u64(p);
        out[i].message_id = ocw_r_u64(p);
        out[i].next_at_ms = ocw_r_u64(p);
        out[i].repeat = ocw_r_u8(p);
        out[i].text = ocw_r_str(p);
    }
    *count = n;
    return r_done(p);
}

ocw_result ocw_decode_linkifiers(ocw_rbuf *p, ocw_linkifier_entry *out, uint16_t cap, uint16_t *count) {
    uint16_t n = ocw_r_u16(p);
    if (n > OCW_MAX_LINKIFIERS || n > cap) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < n && !p->underflow; i++) {
        out[i].linkifier_id = ocw_r_u64(p);
        out[i].position = ocw_r_u16(p);
        out[i].pattern = ocw_r_str(p);
        out[i].address = ocw_r_str(p);
    }
    *count = n;
    return r_done(p);
}

ocw_result ocw_decode_deleted_files(ocw_rbuf *p, ocw_deleted_file *out, uint16_t cap, uint16_t *count) {
    uint16_t n = ocw_r_u16(p);
    if (n > OCW_MAX_DELETED_FILES || n > cap) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < n && !p->underflow; i++) {
        out[i].attachment_id = ocw_r_u64(p);
        out[i].channel_id = ocw_r_u64(p);
        out[i].filename = ocw_r_str(p);
        out[i].size = ocw_r_u64(p);
        out[i].deleted_at = ocw_r_u64(p);
        out[i].deleted_by = ocw_r_u64(p);
        out[i].uploader_id = ocw_r_u64(p);
    }
    *count = n;
    return r_done(p);
}

ocw_result ocw_encode_restore_file(ocw_wbuf *w, uint16_t version, const ocw_restore_file *m) {
    size_t off = frame_begin(w, version, OCW_MSG_RESTORE_FILE);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_restore_file(ocw_rbuf *p, ocw_restore_file *m) {
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_invite_to_channel(ocw_rbuf *p, ocw_channel_member_op *m) {
    m->channel_id = ocw_r_u64(p);
    m->user_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_remove_from_channel(ocw_rbuf *p, ocw_channel_member_op *m) {
    m->channel_id = ocw_r_u64(p);
    m->user_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_list_users(ocw_rbuf *p) {
    return r_done(p);   /* empty payload */
}

ocw_result ocw_decode_user_list(ocw_rbuf *p, ocw_user_list_entry *entries,
                              uint16_t cap, uint16_t *out_count) {
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        uint64_t uid = ocw_r_u64(p);
        uint8_t role = ocw_r_u8(p);
        uint8_t disabled = ocw_r_u8(p);
        ocw_slice email = ocw_r_str(p);
        ocw_slice name = ocw_r_str(p);
        uint64_t avatar = ocw_r_u64(p);
        ocw_slice title = ocw_r_str(p);
        ocw_slice tz = ocw_r_str(p);
        ocw_slice semoji = ocw_r_str(p);
        ocw_slice stext = ocw_r_str(p);
        /* Read unconditionally, like every field above: the cap bounds what is
         * STORED, never what is consumed, or an entry past it desynchronises
         * the rest of the list. */
        ocw_slice fname = ocw_r_str(p);
        ocw_slice prn = ocw_r_str(p);
        ocw_slice voice = ocw_r_str(p);
        uint8_t flags = ocw_r_u8(p);
        uint64_t ooo_start = ocw_r_u64(p);
        uint64_t ooo_end = ocw_r_u64(p);
        ocw_slice ooo_msg = ocw_r_str(p);
        uint64_t last_seen = ocw_r_u64(p);
        ocw_slice pron = ocw_r_str(p);
        if (i < cap) {
            entries[i].last_seen = last_seen;
            entries[i].pronunciation = pron;
            entries[i].ooo_start = ooo_start;
            entries[i].ooo_end = ooo_end;
            entries[i].ooo_message = ooo_msg;
            entries[i].user_id = uid;
            entries[i].role = role;
            entries[i].disabled = disabled;
            entries[i].email = email;
            entries[i].display_name = name;
            entries[i].avatar_id = avatar;
            entries[i].title = title;
            entries[i].timezone = tz;
            entries[i].status_emoji = semoji;
            entries[i].status_text = stext;
            entries[i].full_name = fname;
            entries[i].pronouns = prn;
            entries[i].voice_id = voice;
            entries[i].flags = flags;
        }
    }
    return r_done(p);
}

ocw_result ocw_decode_set_role(ocw_rbuf *p, ocw_set_role *m) {
    m->user_id = ocw_r_u64(p);
    m->role = ocw_r_u8(p);
    return r_done(p);
}

int ocw_email_plausible(const char *s) {
    if (!s) return 0;
    size_t n = strlen(s);
    const char *at = strchr(s, '@');
    if (n > 254 || !at || strchr(at + 1, '@')) return 0;
    size_t local = (size_t)(at - s);
    if (local == 0 || local > 64) return 0;
    for (const char *q = s; q < at; q++) {
        unsigned char c = (unsigned char)*q;
        if (c <= 0x20 || c == 0x7f || c == '<' || c == '>' || c == ',' || c == ';' ||
            c == '"' || c == '(' || c == ')' || c == '[' || c == ']' || c == '\\')
            return 0;
    }
    /* The domain: labels of letters, digits and hyphens (bytes past ASCII for an
     * internationalised name), none empty, and more than one of them. */
    const char *d = at + 1;
    size_t label = 0, labels = 0;
    for (const char *q = d; ; q++) {
        unsigned char c = (unsigned char)*q;
        if (c == '.' || c == '\0') {
            if (label == 0) return 0;
            labels++;
            label = 0;
            if (c == '\0') break;
            continue;
        }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c >= 0x80))
            return 0;
        label++;
    }
    return labels >= 2;
}

int ocw_invite_addresses(const char *text, char (*out)[256], int max, char *bad, size_t bad_cap) {
    int n = 0;
    if (bad && bad_cap) bad[0] = '\0';
    if (!text) return 0;
    const char *p = text;
    for (;;) {
        /* The next piece: up to a separator, or a whole `Name <addr>`, whose
         * name may hold spaces. */
        while (*p == ',' || *p == ';' || *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        const char *a = p, *e;
        const char *lt = NULL;
        for (e = p; *e && *e != ',' && *e != ';' && *e != '\n' && *e != '\r'; e++)
            if (*e == '<') { lt = e; break; }
        if (lt) {
            const char *gt = strchr(lt, '>');
            if (gt) { a = lt + 1; e = gt; p = gt + 1; }
            else { a = lt; for (e = lt; *e && *e != ',' && *e != ';' && *e != ' ' && *e != '\n'; e++) {} p = e; }
        } else {
            for (e = p; *e && *e != ',' && *e != ';' && *e != ' ' && *e != '\t' && *e != '\r' && *e != '\n'; e++) {}
            p = e;
        }
        while (a < e && (*a == ' ' || *a == '\t')) a++;
        size_t len = (size_t)(e - a);
        while (len && (a[len - 1] == ' ' || a[len - 1] == '\t')) len--;
        if (!len) continue;
        char one[256];
        int fits = len < sizeof one;
        size_t cl = fits ? len : sizeof one - 1;
        memcpy(one, a, cl); one[cl] = '\0';
        if (!fits || !ocw_email_plausible(one)) {
            if (bad && bad_cap) { size_t bl = len < bad_cap - 1 ? len : bad_cap - 1; memcpy(bad, a, bl); bad[bl] = '\0'; }
            return -1;
        }
        int dup = 0;
        for (int k = 0; k < n && k < max && !dup; k++) dup = strcasecmp(out[k], one) == 0;
        if (dup) continue;
        if (n < max) memcpy(out[n], one, cl + 1);
        n++;
    }
    return n > max ? max + 1 : n;
}

ocw_result ocw_decode_invite_user(ocw_rbuf *p, ocw_invite_user *m) {
    m->role = ocw_r_u8(p);
    m->email = ocw_r_str(p);
    m->uses = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_decode_remove_user(ocw_rbuf *p, ocw_remove_user *m) {
    m->user_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_reset_credential(ocw_rbuf *p, ocw_reset_credential *m) {
    m->user_id = ocw_r_u64(p);
    m->clear_factors = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_credential_reset(ocw_rbuf *p, ocw_credential_reset *m) {
    m->user_id = ocw_r_u64(p);
    m->token = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_enable_user(ocw_rbuf *p, ocw_enable_user *m) {
    m->user_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_get_profile(ocw_rbuf *p, ocw_get_profile *m) {
    m->user_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_revoke_session(ocw_rbuf *p, ocw_revoke_session *m) {
    m->session_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_set_email(ocw_rbuf *p, ocw_set_email *m) {
    m->email = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_user_updated(ocw_rbuf *p, ocw_user_updated *m) {
    m->user_id = ocw_r_u64(p);
    m->role = ocw_r_u8(p);
    m->disabled = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_invite_created(ocw_rbuf *p, ocw_invite_created *m) {
    m->token = ocw_r_bytes(p);
    m->role = ocw_r_u8(p);
    m->expires_at = ocw_r_u64(p);
    m->uses = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_decode_set_display_name(ocw_rbuf *p, ocw_set_display_name *m) {
    m->name = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_profile_updated(ocw_rbuf *p, ocw_profile_updated *m) {
    m->user_id = ocw_r_u64(p);
    m->display_name = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_search(ocw_rbuf *p, ocw_search *m) {
    m->query      = ocw_r_str(p);
    m->limit      = ocw_r_u16(p);
    m->before_id  = ocw_r_u64(p);
    m->from_name  = ocw_r_str(p);
    m->in_channel = ocw_r_str(p);
    m->has_mask   = ocw_r_u8(p);
    m->after_ms   = ocw_r_u64(p);
    m->before_ms  = ocw_r_u64(p);
    m->sort        = ocw_r_u8(p);
    m->cursor_rank = (int64_t)ocw_r_u64(p);
    m->channel_id  = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_search_results(ocw_rbuf *p, ocw_search_result_entry *entries,
                                   uint16_t cap, uint16_t *out_count, uint8_t *out_truncated) {
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        uint64_t mid = ocw_r_u64(p);
        uint64_t ch = ocw_r_u64(p);
        uint64_t author = ocw_r_u64(p);
        uint64_t ts = ocw_r_u64(p);
        ocw_slice snip = ocw_r_str(p);
        uint8_t act = ocw_r_u8(p);
        int64_t rank = (int64_t)ocw_r_u64(p);
        uint64_t call = ocw_r_u64(p), line = ocw_r_u64(p);
        if (i < cap) {
            entries[i].call_id = call;
            entries[i].line_id = line;
            entries[i].message_id = mid;
            entries[i].channel_id = ch;
            entries[i].author_id = author;
            entries[i].server_time = ts;
            entries[i].snippet = snip;
            entries[i].action = act;
            entries[i].rank = rank;
        }
    }
    uint8_t trunc = ocw_r_u8(p);
    if (out_truncated) *out_truncated = trunc;
    return r_done(p);
}

ocw_result ocw_decode_backfill_request(ocw_rbuf *p, ocw_cursor *cursors,
                                     uint16_t cap, uint16_t *out_count) {
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        uint64_t ch = ocw_r_u64(p);
        uint64_t after = ocw_r_u64(p);
        if (i < cap) { cursors[i].channel_id = ch; cursors[i].after_message_id = after; }
    }
    return r_done(p);
}

ocw_result ocw_decode_backfill_done(ocw_rbuf *p, ocw_backfill_done *m) {
    m->high_water = ocw_r_u64(p);
    m->more = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_decode_error(ocw_rbuf *p, ocw_error *m) {
    m->code = ocw_r_u16(p);
    m->fatal = ocw_r_u8(p);
    m->context = ocw_r_bytes(p);
    m->message = ocw_r_str(p);
    return r_done(p);
}

/* --- Inner credential codec (AUTH.md §2; PROTOCOL.md §4.2) --------------- */

ocw_result ocw_encode_local_credential(ocw_wbuf *w, ocw_slice username, ocw_slice password) {
    ocw_w_str(w, username);
    ocw_w_str(w, password);
    return w->overflow ? OCW_E_OVERFLOW : OCW_OK;
}

ocw_result ocw_parse_local_credential(ocw_slice credential, ocw_slice *username, ocw_slice *password) {
    ocw_rbuf r;
    ocw_rbuf_init(&r, credential.ptr, credential.len);
    ocw_slice u = ocw_r_str(&r);
    ocw_slice p = ocw_r_str(&r);
    if (r_done(&r) != OCW_OK) return OCW_E_MALFORMED;
    if (username) *username = u;
    if (password) *password = p;
    return OCW_OK;
}

/* ---- invite management (REQ-026) + webhook lifecycle ------- */

ocw_result ocw_encode_set_webhook_state(ocw_wbuf *w, uint16_t version, const ocw_set_webhook_state *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_WEBHOOK_STATE);
    ocw_w_u64(w, m->webhook_id);
    ocw_w_u8(w, m->disabled);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_webhook_state(ocw_rbuf *p, ocw_set_webhook_state *m) {
    m->webhook_id = ocw_r_u64(p);
    m->disabled   = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_encode_rotate_webhook(ocw_wbuf *w, uint16_t version, const ocw_rotate_webhook *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ROTATE_WEBHOOK);
    ocw_w_u64(w, m->webhook_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_rotate_webhook(ocw_rbuf *p, ocw_rotate_webhook *m) {
    m->webhook_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_list_invites(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_INVITES);
    return frame_end(w, off);
}

/* The token is NOT in this frame and must never be: only its SHA-256 is stored, and
 * a list any admin can pull is not a place to hand back credentials. */
ocw_result ocw_encode_invite_list(ocw_wbuf *w, uint16_t version, const ocw_invite_list *m) {
    size_t off = frame_begin(w, version, OCW_MSG_INVITE_LIST);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->entries[i].invite_id);
        ocw_w_u8(w, m->entries[i].role);
        ocw_w_u64(w, m->entries[i].created_at);
        ocw_w_u64(w, m->entries[i].expires_at);
        ocw_w_u64(w, m->entries[i].created_by);
        ocw_w_u16(w, m->entries[i].uses);
        ocw_w_u16(w, m->entries[i].used);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_invite_list(ocw_rbuf *p, ocw_invite_entry *entries, uint16_t cap,
                               uint16_t *out_count) {
    uint16_t count = ocw_r_u16(p);
    if (out_count) *out_count = count < cap ? count : cap;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_invite_entry e;
        e.invite_id  = ocw_r_u64(p);
        e.role       = ocw_r_u8(p);
        e.created_at = ocw_r_u64(p);
        e.expires_at = ocw_r_u64(p);
        e.created_by = ocw_r_u64(p);
        e.uses       = ocw_r_u16(p);
        e.used       = ocw_r_u16(p);
        if (i < cap) entries[i] = e;   /* drain the rest so the frame still validates */
    }
    return r_done(p);
}

ocw_result ocw_encode_revoke_invite(ocw_wbuf *w, uint16_t version, const ocw_revoke_invite *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REVOKE_INVITE);
    ocw_w_u64(w, m->invite_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_revoke_invite(ocw_rbuf *p, ocw_revoke_invite *m) {
    m->invite_id = ocw_r_u64(p);
    return r_done(p);
}

/* The S->C ack. Same single field as the request, but its own opcode — the first
 * attempt re-tagged the request frame in place, which wrote over the VERSION field
 * because msg_type sits at offset 6, not 2. A frame is cheaper than that class of
 * bug. */
ocw_result ocw_encode_invite_revoked(ocw_wbuf *w, uint16_t version, const ocw_revoke_invite *m) {
    size_t off = frame_begin(w, version, OCW_MSG_INVITE_REVOKED);
    ocw_w_u64(w, m->invite_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_invite_revoked(ocw_rbuf *p, ocw_revoke_invite *m) {
    m->invite_id = ocw_r_u64(p);
    return r_done(p);
}

/* Mute (REQ-137) and mark-unread (REQ-235). */

ocw_result ocw_encode_set_mute(ocw_wbuf *w, uint16_t version, const ocw_set_mute *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_MUTE);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->muted);
    ocw_w_u32(w, m->minutes);            /* REQ-137, protocol 52 */
    return frame_end(w, off);
}

ocw_result ocw_decode_set_mute(ocw_rbuf *p, ocw_set_mute *m) {
    m->channel_id = ocw_r_u64(p);
    m->muted      = ocw_r_u8(p);
    m->minutes    = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_encode_set_read_cursor(ocw_wbuf *w, uint16_t version, const ocw_set_read_cursor *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_READ_CURSOR);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_read_cursor(ocw_rbuf *p, ocw_set_read_cursor *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    return r_done(p);
}

/* Custom status (REQ-241/122) and profile fields (REQ-240). */

ocw_result ocw_encode_set_status(ocw_wbuf *w, uint16_t version, const ocw_set_status *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_STATUS);
    ocw_w_str(w, m->emoji);
    ocw_w_str(w, m->text);
    ocw_w_u64(w, m->expires_at);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_status(ocw_rbuf *p, ocw_set_status *m) {
    m->emoji      = ocw_r_str(p);
    m->text       = ocw_r_str(p);
    m->expires_at = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_set_profile(ocw_wbuf *w, uint16_t version, const ocw_set_profile *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_PROFILE);
    ocw_w_str(w, m->full_name);
    ocw_w_str(w, m->title);
    ocw_w_str(w, m->pronouns);
    ocw_w_str(w, m->phone);
    ocw_w_str(w, m->timezone);
    ocw_w_str(w, m->voice_id);
    ocw_w_str(w, m->pronunciation);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_profile(ocw_rbuf *p, ocw_set_profile *m) {
    m->full_name = ocw_r_str(p);
    m->title     = ocw_r_str(p);
    m->pronouns  = ocw_r_str(p);
    m->phone     = ocw_r_str(p);
    m->timezone  = ocw_r_str(p);
    m->voice_id  = ocw_r_str(p);
    m->pronunciation = ocw_r_str(p);
    return r_done(p);
}

/* One frame per PERSON, not per field: a roster wants everything it shows about
 * somebody in a single message, and it doubles as the push when any of it changes. */
ocw_result ocw_encode_profile_info(ocw_wbuf *w, uint16_t version, const ocw_profile_info *m) {
    if (m->n_fields > OCW_MAX_PROFILE_FIELDS) return OCW_E_OVERFLOW;
    size_t off = frame_begin(w, version, OCW_MSG_PROFILE_INFO);
    ocw_w_u64(w, m->user_id);
    ocw_w_str(w, m->display_name);
    ocw_w_str(w, m->email);
    ocw_w_str(w, m->status_emoji);
    ocw_w_str(w, m->status_text);
    ocw_w_u64(w, m->status_expires);
    ocw_w_str(w, m->title);
    ocw_w_str(w, m->timezone);
    ocw_w_u64(w, m->avatar_id);
    ocw_w_u8(w, m->role);
    ocw_w_str(w, m->full_name);
    ocw_w_str(w, m->pronouns);
    ocw_w_str(w, m->phone);
    ocw_w_str(w, m->voice_id);
    ocw_w_u8(w, m->n_fields);
    for (uint8_t i = 0; i < m->n_fields; i++) {
        ocw_w_u64(w, m->fields[i].field_id);
        ocw_w_str(w, m->fields[i].value);
    }
    ocw_w_u64(w, m->ooo_start);
    ocw_w_u64(w, m->ooo_end);
    ocw_w_str(w, m->ooo_message);
    ocw_w_str(w, m->pronunciation);
    return frame_end(w, off);
}

/* The workspace's profile fields (SET_PROFILE_FIELD, PROFILE_FIELDS) and a
 * person's value for one (SET_PROFILE_FIELD_VALUE). */
ocw_result ocw_encode_set_profile_field(ocw_wbuf *w, uint16_t version, const ocw_set_profile_field *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_PROFILE_FIELD);
    ocw_w_u64(w, m->field_id);
    ocw_w_u8(w, m->op);
    ocw_w_u8(w, m->kind);
    ocw_w_u16(w, m->position);
    ocw_w_str(w, m->label);
    ocw_w_str(w, m->section);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_profile_field(ocw_rbuf *p, ocw_set_profile_field *m) {
    m->field_id = ocw_r_u64(p);
    m->op       = ocw_r_u8(p);
    m->kind     = ocw_r_u8(p);
    m->position = ocw_r_u16(p);
    m->label    = ocw_r_str(p);
    m->section  = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_profile_fields(ocw_wbuf *w, uint16_t version, const ocw_profile_fields *m) {
    if (m->count > OCW_MAX_PROFILE_FIELDS) return OCW_E_OVERFLOW;
    size_t off = frame_begin(w, version, OCW_MSG_PROFILE_FIELDS);
    ocw_w_u8(w, m->count);
    for (uint8_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->fields[i].field_id);
        ocw_w_u8(w, m->fields[i].kind);
        ocw_w_u16(w, m->fields[i].position);
        ocw_w_str(w, m->fields[i].label);
        ocw_w_str(w, m->fields[i].section);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_profile_fields(ocw_rbuf *p, ocw_profile_field *out, uint8_t *out_n) {
    uint8_t n = ocw_r_u8(p);
    if (n > OCW_MAX_PROFILE_FIELDS) return OCW_E_MALFORMED;
    for (uint8_t i = 0; i < n; i++) {
        out[i].field_id = ocw_r_u64(p);
        out[i].kind     = ocw_r_u8(p);
        out[i].position = ocw_r_u16(p);
        out[i].label    = ocw_r_str(p);
        out[i].section  = ocw_r_str(p);
    }
    *out_n = n;
    return r_done(p);
}

ocw_result ocw_encode_set_profile_field_value(ocw_wbuf *w, uint16_t version, const ocw_profile_field_value *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_PROFILE_FIELD_VALUE);
    ocw_w_u64(w, m->field_id);
    ocw_w_str(w, m->value);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_profile_field_value(ocw_rbuf *p, ocw_profile_field_value *m) {
    m->field_id = ocw_r_u64(p);
    m->value    = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_profile_info(ocw_rbuf *p, ocw_profile_info *m) {
    m->user_id        = ocw_r_u64(p);
    m->display_name   = ocw_r_str(p);
    m->email          = ocw_r_str(p);
    m->status_emoji   = ocw_r_str(p);
    m->status_text    = ocw_r_str(p);
    m->status_expires = ocw_r_u64(p);
    m->title          = ocw_r_str(p);
    m->timezone       = ocw_r_str(p);
    m->avatar_id      = ocw_r_u64(p);
    m->role           = ocw_r_u8(p);
    m->full_name      = ocw_r_str(p);
    m->pronouns       = ocw_r_str(p);
    m->phone          = ocw_r_str(p);
    m->voice_id       = ocw_r_str(p);
    m->n_fields       = ocw_r_u8(p);
    if (m->n_fields > OCW_MAX_PROFILE_FIELDS) return OCW_E_MALFORMED;
    for (uint8_t i = 0; i < m->n_fields; i++) {
        m->fields[i].field_id = ocw_r_u64(p);
        m->fields[i].value    = ocw_r_str(p);
    }
    m->ooo_start      = ocw_r_u64(p);
    m->ooo_end        = ocw_r_u64(p);
    m->ooo_message    = ocw_r_str(p);
    m->pronunciation  = ocw_r_str(p);
    return r_done(p);
}

/* Which channels hold files. */

ocw_result ocw_encode_list_file_channels(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_FILE_CHANNELS);
    return frame_end(w, off);
}

ocw_result ocw_encode_file_channels(ocw_wbuf *w, uint16_t version, const ocw_file_channels *m) {
    size_t off = frame_begin(w, version, OCW_MSG_FILE_CHANNELS);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->entries[i].channel_id);
        ocw_w_u32(w, m->entries[i].count);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_file_channels(ocw_rbuf *p, ocw_file_channel_entry *entries, uint16_t cap,
                                  uint16_t *out_count) {
    uint16_t count = ocw_r_u16(p);
    if (out_count) *out_count = count < cap ? count : cap;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        uint64_t cid = ocw_r_u64(p);
        uint32_t n   = ocw_r_u32(p);
        if (i < cap) { entries[i].channel_id = cid; entries[i].count = n; }
    }
    return r_done(p);
}

/* The caller's active sessions (REQ-182). Tokens are never listed: only their hashes
 * are stored, and a list is not a place to hand credentials back. */

ocw_result ocw_encode_list_sessions(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_SESSIONS);
    return frame_end(w, off);
}

ocw_result ocw_encode_mark_all_read(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_MARK_ALL_READ);
    return frame_end(w, off);
}

ocw_result ocw_encode_get_channel_description(ocw_wbuf *w, uint16_t version,
                                            const ocw_get_channel_description *m) {
    size_t off = frame_begin(w, version, OCW_MSG_GET_CHANNEL_DESCRIPTION);
    ocw_w_u64(w, m->channel_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_get_channel_info(ocw_wbuf *w, uint16_t version, const ocw_get_channel_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_GET_CHANNEL_INFO);
    ocw_w_u64(w, m->channel_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_get_channel_info(ocw_rbuf *p, ocw_get_channel_info *m) {
    m->channel_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_channel_description(ocw_wbuf *w, uint16_t version,
                                        const ocw_channel_description *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CHANNEL_DESCRIPTION);
    ocw_w_u64(w, m->channel_id);
    ocw_w_str(w, m->description);
    return frame_end(w, off);
}

ocw_result ocw_encode_session_list(ocw_wbuf *w, uint16_t version, const ocw_session_list *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SESSION_LIST);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_u64(w, m->entries[i].session_id);
        ocw_w_u64(w, m->entries[i].created_at);
        ocw_w_u64(w, m->entries[i].last_seen);
        ocw_w_u64(w, m->entries[i].expires_at);
        ocw_w_u8(w, m->entries[i].current);
        ocw_w_str(w, m->entries[i].device_label);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_session_list(ocw_rbuf *p, ocw_session_entry *entries, uint16_t cap,
                                 uint16_t *out_count) {
    uint16_t count = ocw_r_u16(p);
    if (out_count) *out_count = count < cap ? count : cap;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_session_entry e;
        e.session_id   = ocw_r_u64(p);
        e.created_at   = ocw_r_u64(p);
        e.last_seen    = ocw_r_u64(p);
        e.expires_at   = ocw_r_u64(p);
        e.current      = ocw_r_u8(p);
        e.device_label = ocw_r_str(p);
        if (i < cap) entries[i] = e;
    }
    return r_done(p);
}

/* The global notification default (REQ-134). */
ocw_result ocw_encode_set_notify_default(ocw_wbuf *w, uint16_t version, const ocw_set_notify_default *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_NOTIFY_DEFAULT);
    ocw_w_u8(w, m->level);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_notify_default(ocw_rbuf *p, ocw_set_notify_default *m) {
    m->level = ocw_r_u8(p);
    return r_done(p);
}

/* The avatar. */
ocw_result ocw_encode_set_avatar(ocw_wbuf *w, uint16_t version, const ocw_set_avatar *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_AVATAR);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_avatar(ocw_rbuf *p, ocw_set_avatar *m) {
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

/* A group DM (REQ-056). */
ocw_result ocw_encode_open_group_dm(ocw_wbuf *w, uint16_t version, const ocw_open_group_dm *m) {
    size_t off = frame_begin(w, version, OCW_MSG_OPEN_GROUP_DM);
    uint16_t n = m->count > OCW_MAX_GROUP_DM ? (uint16_t)OCW_MAX_GROUP_DM : m->count;
    ocw_w_u16(w, n);
    for (uint16_t i = 0; i < n; i++) ocw_w_u64(w, m->user_ids[i]);
    return frame_end(w, off);
}

ocw_result ocw_encode_add_to_dm(ocw_wbuf *w, uint16_t version, const ocw_add_to_dm *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ADD_TO_DM);
    uint16_t n = m->count > OCW_MAX_GROUP_DM ? (uint16_t)OCW_MAX_GROUP_DM : m->count;
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->history);
    ocw_w_u16(w, n);
    for (uint16_t i = 0; i < n; i++) ocw_w_u64(w, m->user_ids[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_add_to_dm(ocw_rbuf *p, ocw_add_to_dm *m) {
    memset(m, 0, sizeof *m);
    m->channel_id = ocw_r_u64(p);
    m->history = ocw_r_u8(p);
    uint16_t n = ocw_r_u16(p);
    if (n == 0 || n > OCW_MAX_GROUP_DM || m->history > OCW_DM_HISTORY_FROM_NOW) return OCW_E_MALFORMED;
    m->count = n;
    for (uint16_t i = 0; i < n; i++) m->user_ids[i] = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_decode_open_group_dm(ocw_rbuf *p, ocw_open_group_dm *m) {
    memset(m, 0, sizeof *m);
    uint16_t n = ocw_r_u16(p);
    /* A count beyond the cap is not clamped silently: the ids would be read as
     * whatever followed, and a wrong participant set is worse than a refusal. */
    if (n > OCW_MAX_GROUP_DM) return OCW_E_MALFORMED;
    m->count = n;
    for (uint16_t i = 0; i < n; i++) m->user_ids[i] = ocw_r_u64(p);
    return r_done(p);
}

/* User groups (REQ-307-309). */
ocw_result ocw_encode_list_groups(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_GROUPS);
    return frame_end(w, off);
}

ocw_result ocw_decode_list_groups(ocw_rbuf *p) { return r_done(p); }

ocw_result ocw_encode_create_group(ocw_wbuf *w, uint16_t version, const ocw_create_group *m) {
    size_t off = frame_begin(w, version, OCW_MSG_CREATE_GROUP);
    ocw_w_str(w, m->handle);
    ocw_w_str(w, m->name);
    ocw_w_str(w, m->description);
    return frame_end(w, off);
}

ocw_result ocw_decode_create_group(ocw_rbuf *p, ocw_create_group *m) {
    m->handle = ocw_r_str(p);
    m->name = ocw_r_str(p);
    m->description = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_update_group(ocw_wbuf *w, uint16_t version, const ocw_update_group *m) {
    size_t off = frame_begin(w, version, OCW_MSG_UPDATE_GROUP);
    ocw_w_u64(w, m->group_id);
    ocw_w_str(w, m->handle);
    ocw_w_str(w, m->name);
    ocw_w_str(w, m->description);
    return frame_end(w, off);
}

ocw_result ocw_decode_update_group(ocw_rbuf *p, ocw_update_group *m) {
    m->group_id = ocw_r_u64(p);
    m->handle = ocw_r_str(p);
    m->name = ocw_r_str(p);
    m->description = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_delete_group(ocw_wbuf *w, uint16_t version, const ocw_group_ref *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DELETE_GROUP);
    ocw_w_u64(w, m->group_id);
    return frame_end(w, off);
}

ocw_result ocw_encode_group_deleted(ocw_wbuf *w, uint16_t version, const ocw_group_ref *m) {
    size_t off = frame_begin(w, version, OCW_MSG_GROUP_DELETED);
    ocw_w_u64(w, m->group_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_group_ref(ocw_rbuf *p, ocw_group_ref *m) {
    m->group_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_group_members_op(ocw_wbuf *w, uint16_t version, uint16_t type,
                                     const ocw_group_members_op *m) {
    if (type != OCW_MSG_GROUP_ADD_MEMBERS && type != OCW_MSG_GROUP_REMOVE_MEMBERS) return OCW_E_MALFORMED;
    if (m->count > OCW_MAX_GROUP_OP) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, type);
    ocw_w_u64(w, m->group_id);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) ocw_w_u64(w, m->user_ids[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_group_members_op(ocw_rbuf *p, ocw_group_members_op *m) {
    m->group_id = ocw_r_u64(p);
    uint16_t n = ocw_r_u16(p);
    if (n > OCW_MAX_GROUP_OP) return OCW_E_MALFORMED;
    m->count = n;
    for (uint16_t i = 0; i < n; i++) m->user_ids[i] = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_group_info(ocw_wbuf *w, uint16_t version, const ocw_group_info *m) {
    if (m->count > OCW_MAX_GROUP_MEMBERS) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_GROUP_INFO);
    ocw_w_u64(w, m->group_id);
    ocw_w_str(w, m->handle);
    ocw_w_str(w, m->name);
    ocw_w_str(w, m->description);
    ocw_w_u64(w, m->created_by);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) ocw_w_u64(w, m->members[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_group_info(ocw_rbuf *p, ocw_group_info *m, uint64_t *members, uint16_t cap) {
    m->group_id = ocw_r_u64(p);
    m->handle = ocw_r_str(p);
    m->name = ocw_r_str(p);
    m->description = ocw_r_str(p);
    m->created_by = ocw_r_u64(p);
    uint16_t n = ocw_r_u16(p);
    if (n > cap || n > OCW_MAX_GROUP_MEMBERS) return OCW_E_MALFORMED;
    m->count = n;
    for (uint16_t i = 0; i < n; i++) members[i] = ocw_r_u64(p);
    m->members = members;
    return r_done(p);
}

ocw_result ocw_encode_groups_end(ocw_wbuf *w, uint16_t version, const ocw_groups_end *m) {
    size_t off = frame_begin(w, version, OCW_MSG_GROUPS_END);
    ocw_w_u16(w, m->count);
    return frame_end(w, off);
}

ocw_result ocw_decode_groups_end(ocw_rbuf *p, ocw_groups_end *m) {
    m->count = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_encode_channel_group_op(ocw_wbuf *w, uint16_t version, uint16_t type,
                                     const ocw_channel_group_op *m) {
    if (type != OCW_MSG_CHANNEL_ADD_GROUP && type != OCW_MSG_CHANNEL_REMOVE_GROUP) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, type);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->group_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_channel_group_op(ocw_rbuf *p, ocw_channel_group_op *m) {
    m->channel_id = ocw_r_u64(p);
    m->group_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_channel_groups(ocw_wbuf *w, uint16_t version, const ocw_channel_groups *m) {
    if (m->count > OCW_MAX_CHANNEL_GROUPS) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_CHANNEL_GROUPS);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) ocw_w_u64(w, m->group_ids[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_channel_groups(ocw_rbuf *p, ocw_channel_groups *m, uint64_t *group_ids, uint16_t cap) {
    m->channel_id = ocw_r_u64(p);
    uint16_t n = ocw_r_u16(p);
    if (n > cap || n > OCW_MAX_CHANNEL_GROUPS) return OCW_E_MALFORMED;
    m->count = n;
    for (uint16_t i = 0; i < n; i++) group_ids[i] = ocw_r_u64(p);
    m->group_ids = group_ids;
    return r_done(p);
}

ocw_result ocw_encode_channel_via_group(ocw_wbuf *w, uint16_t version, const ocw_channel_via_group *m) {
    if (m->count > OCW_MAX_MEMBER_LIST) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_CHANNEL_VIA_GROUP);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) ocw_w_u64(w, m->user_ids[i]);
    return frame_end(w, off);
}

ocw_result ocw_decode_channel_via_group(ocw_rbuf *p, ocw_channel_via_group *m, uint64_t *user_ids, uint16_t cap) {
    m->channel_id = ocw_r_u64(p);
    uint16_t n = ocw_r_u16(p);
    if (n > cap || n > OCW_MAX_MEMBER_LIST) return OCW_E_MALFORMED;
    m->count = n;
    for (uint16_t i = 0; i < n; i++) user_ids[i] = ocw_r_u64(p);
    m->user_ids = user_ids;
    return r_done(p);
}

ocw_result ocw_encode_mention_unresolved_more(ocw_wbuf *w, uint16_t version, const ocw_mention_unresolved_more *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MENTION_UNRESOLVED_MORE);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u16(w, m->total);
    return frame_end(w, off);
}

ocw_result ocw_decode_mention_unresolved_more(ocw_rbuf *p, ocw_mention_unresolved_more *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->total = ocw_r_u16(p);
    return r_done(p);
}

/* A delete taken back (REQ-052). */
ocw_result ocw_encode_restore(ocw_wbuf *w, uint16_t version, const ocw_restore *m) {
    size_t off = frame_begin(w, version, OCW_MSG_RESTORE);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_restore(ocw_rbuf *p, ocw_restore *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    return r_done(p);
}

/* Critical failures (REQ-263). */
ocw_result ocw_encode_alerts_summary(ocw_wbuf *w, uint16_t version, const ocw_alerts_summary *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ALERTS_SUMMARY);
    ocw_w_u32(w, m->unacked);
    ocw_w_u32(w, m->current);
    return frame_end(w, off);
}

ocw_result ocw_decode_alerts_summary(ocw_rbuf *p, ocw_alerts_summary *m) {
    m->unacked = ocw_r_u32(p);
    m->current = ocw_r_u32(p);
    return r_done(p);
}

ocw_result ocw_encode_alerts_list(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_ALERTS_LIST);
    return frame_end(w, off);
}

ocw_result ocw_encode_alerts(ocw_wbuf *w, uint16_t version, const ocw_alerts *m) {
    if (m->count > OCW_MAX_ALERTS) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < m->count; i++)
        if (m->alerts[i].key.len > OCW_MAX_ALERT_KEY || m->alerts[i].message.len > OCW_MAX_ALERT_MESSAGE)
            return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_ALERTS);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        const ocw_alert *a = &m->alerts[i];
        ocw_w_u64(w, a->id); ocw_w_u64(w, a->first_ms); ocw_w_u64(w, a->last_ms);
        ocw_w_u32(w, a->count); ocw_w_u8(w, a->current); ocw_w_u8(w, a->acked);
        ocw_w_str(w, a->key); ocw_w_str(w, a->message);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_alerts(ocw_rbuf *p, ocw_alerts *m, ocw_alert *out, uint16_t cap) {
    uint16_t n = ocw_r_u16(p);
    if (n > cap || n > OCW_MAX_ALERTS) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < n; i++) {
        ocw_alert *a = &out[i];
        a->id = ocw_r_u64(p); a->first_ms = ocw_r_u64(p); a->last_ms = ocw_r_u64(p);
        a->count = ocw_r_u32(p); a->current = ocw_r_u8(p); a->acked = ocw_r_u8(p);
        a->key = ocw_r_str(p); a->message = ocw_r_str(p);
        if (a->key.len > OCW_MAX_ALERT_KEY || a->message.len > OCW_MAX_ALERT_MESSAGE) return OCW_E_MALFORMED;
    }
    m->count = n;
    m->alerts = out;
    return r_done(p);
}

ocw_result ocw_encode_alert_ack(ocw_wbuf *w, uint16_t version, const ocw_alert_ack *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ALERT_ACK);
    ocw_w_u64(w, m->alert_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_alert_ack(ocw_rbuf *p, ocw_alert_ack *m) {
    m->alert_id = ocw_r_u64(p);
    return r_done(p);
}

/* Custom emoji (REQ-072). */
ocw_result ocw_encode_add_emoji(ocw_wbuf *w, uint16_t version, const ocw_add_emoji *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ADD_EMOJI);
    ocw_w_str(w, m->name);
    ocw_w_u64(w, m->attachment_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_add_emoji(ocw_rbuf *p, ocw_add_emoji *m) {
    m->name = ocw_r_str(p);
    m->attachment_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_delete_emoji(ocw_wbuf *w, uint16_t version, const ocw_delete_emoji *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DELETE_EMOJI);
    ocw_w_str(w, m->name);
    return frame_end(w, off);
}

ocw_result ocw_decode_delete_emoji(ocw_rbuf *p, ocw_delete_emoji *m) {
    m->name = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_list_emoji(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_EMOJI);
    return frame_end(w, off);
}

ocw_result ocw_decode_list_emoji(ocw_rbuf *p) { return r_done(p); }

ocw_result ocw_encode_emoji_list(ocw_wbuf *w, uint16_t version, const ocw_emoji_list *m) {
    size_t off = frame_begin(w, version, OCW_MSG_EMOJI_LIST);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) {
        ocw_w_str(w, m->entries[i].name);
        ocw_w_u64(w, m->entries[i].attachment_id);
        ocw_w_u64(w, m->entries[i].created_by);
        ocw_w_u64(w, m->entries[i].created_at);
        uint8_t na = m->entries[i].n_aliases > OCW_MAX_EMOJI_ALIASES ? (uint8_t)OCW_MAX_EMOJI_ALIASES
                                                                    : m->entries[i].n_aliases;
        ocw_w_u8(w, na);
        for (uint8_t k = 0; k < na; k++) ocw_w_str(w, m->entries[i].aliases[k]);
    }
    return frame_end(w, off);
}

ocw_result ocw_encode_rename_emoji(ocw_wbuf *w, uint16_t version, const ocw_rename_emoji *m) {
    size_t off = frame_begin(w, version, OCW_MSG_RENAME_EMOJI);
    ocw_w_str(w, m->name);
    ocw_w_str(w, m->new_name);
    return frame_end(w, off);
}

ocw_result ocw_decode_rename_emoji(ocw_rbuf *p, ocw_rename_emoji *m) {
    m->name     = ocw_r_str(p);
    m->new_name = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_decode_emoji_list(ocw_rbuf *p, ocw_emoji_entry *entries, uint16_t cap,
                               uint16_t *out_count) {
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_slice nm = ocw_r_str(p);
        uint64_t aid = ocw_r_u64(p);
        uint64_t by = ocw_r_u64(p);
        uint64_t at = ocw_r_u64(p);
        uint8_t na = ocw_r_u8(p);
        if (na > OCW_MAX_EMOJI_ALIASES) return OCW_E_MALFORMED;
        ocw_slice al[OCW_MAX_EMOJI_ALIASES];
        for (uint8_t k = 0; k < na; k++) al[k] = ocw_r_str(p);
        if (i < cap) {
            entries[i].name = nm;
            entries[i].attachment_id = aid;
            entries[i].created_by = by;
            entries[i].created_at = at;
            entries[i].n_aliases = na;
            for (uint8_t k = 0; k < na; k++) entries[i].aliases[k] = al[k];
        }
    }
    return r_done(p);
}

/* ---- A channel's bookmarks (protocol 64) ---- */

ocw_result ocw_encode_list_bookmarks(ocw_wbuf *w, uint16_t version, const ocw_list_bookmarks *m) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_BOOKMARKS);
    ocw_w_u64(w, m->channel_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_list_bookmarks(ocw_rbuf *p, ocw_list_bookmarks *m) {
    m->channel_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_bookmarks(ocw_wbuf *w, uint16_t version, const ocw_bookmarks *m) {
    if (m->n > OCW_MAX_BOOKMARKS) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_BOOKMARKS);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u16(w, m->n);
    for (uint16_t i = 0; i < m->n; i++) {
        ocw_w_u64(w, m->items[i].id);
        ocw_w_str(w, m->items[i].title);
        ocw_w_str(w, m->items[i].address);
        ocw_w_u8 (w, m->items[i].as_tab ? 1 : 0);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_bookmarks(ocw_rbuf *p, ocw_bookmarks *m) {
    m->channel_id = ocw_r_u64(p);
    m->n = ocw_r_u16(p);
    if (m->n > OCW_MAX_BOOKMARKS) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < m->n; i++) {
        m->items[i].id = ocw_r_u64(p);
        m->items[i].title = ocw_r_str(p);
        m->items[i].address = ocw_r_str(p);
        m->items[i].as_tab = ocw_r_u8(p);
        if (m->items[i].title.len > OCW_MAX_BOOKMARK_TITLE || m->items[i].address.len > OCW_MAX_BOOKMARK_ADDRESS)
            return OCW_E_MALFORMED;
    }
    return r_done(p);
}

ocw_result ocw_encode_set_bookmark(ocw_wbuf *w, uint16_t version, const ocw_set_bookmark *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_BOOKMARK);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->bookmark_id);
    ocw_w_str(w, m->title);
    ocw_w_str(w, m->address);
    ocw_w_u8(w, m->as_tab ? 1 : 0);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_bookmark(ocw_rbuf *p, ocw_set_bookmark *m) {
    m->channel_id = ocw_r_u64(p);
    m->bookmark_id = ocw_r_u64(p);
    m->title = ocw_r_str(p);
    m->address = ocw_r_str(p);
    m->as_tab = ocw_r_u8(p);
    return r_done(p);
}

ocw_result ocw_encode_remove_bookmark(ocw_wbuf *w, uint16_t version, const ocw_remove_bookmark *m) {
    size_t off = frame_begin(w, version, OCW_MSG_REMOVE_BOOKMARK);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->bookmark_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_remove_bookmark(ocw_rbuf *p, ocw_remove_bookmark *m) {
    m->channel_id = ocw_r_u64(p);
    m->bookmark_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_move_bookmark(ocw_wbuf *w, uint16_t version, const ocw_move_bookmark *m) {
    size_t off = frame_begin(w, version, OCW_MSG_MOVE_BOOKMARK);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->bookmark_id);
    ocw_w_u16(w, m->position);
    return frame_end(w, off);
}

ocw_result ocw_decode_move_bookmark(ocw_rbuf *p, ocw_move_bookmark *m) {
    m->channel_id = ocw_r_u64(p);
    m->bookmark_id = ocw_r_u64(p);
    m->position = ocw_r_u16(p);
    return r_done(p);
}

/* ---- A conversation closed (protocol 73) ---- */

static ocw_result enc_closed(ocw_wbuf *w, uint16_t version, uint16_t type, const ocw_set_closed *m) {
    size_t off = frame_begin(w, version, type);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->closed ? 1 : 0);
    return frame_end(w, off);
}
ocw_result ocw_encode_set_closed(ocw_wbuf *w, uint16_t version, const ocw_set_closed *m) {
    return enc_closed(w, version, OCW_MSG_SET_CLOSED, m);
}
ocw_result ocw_encode_conversation_closed(ocw_wbuf *w, uint16_t version, const ocw_set_closed *m) {
    return enc_closed(w, version, OCW_MSG_CONVERSATION_CLOSED, m);
}
ocw_result ocw_decode_set_closed(ocw_rbuf *p, ocw_set_closed *m) {
    m->channel_id = ocw_r_u64(p);
    m->closed = ocw_r_u8(p);
    if (m->closed > 1) return OCW_E_MALFORMED;
    return r_done(p);
}

/* ---- A DM turned into a private channel (protocol 74) ---- */

ocw_result ocw_encode_propose_dm_conversion(ocw_wbuf *w, uint16_t version, const ocw_propose_dm_conversion *m) {
    size_t off = frame_begin(w, version, OCW_MSG_PROPOSE_DM_CONVERSION);
    ocw_w_u64(w, m->channel_id);
    ocw_w_str(w, m->name);
    return frame_end(w, off);
}
ocw_result ocw_decode_propose_dm_conversion(ocw_rbuf *p, ocw_propose_dm_conversion *m) {
    m->channel_id = ocw_r_u64(p);
    m->name = ocw_r_str(p);
    if (m->name.len > OCW_MAX_CHANNEL_NAME) return OCW_E_MALFORMED;
    return r_done(p);
}
ocw_result ocw_encode_answer_dm_conversion(ocw_wbuf *w, uint16_t version, const ocw_answer_dm_conversion *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ANSWER_DM_CONVERSION);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u8(w, m->agree ? 1 : 0);
    return frame_end(w, off);
}
ocw_result ocw_decode_answer_dm_conversion(ocw_rbuf *p, ocw_answer_dm_conversion *m) {
    m->channel_id = ocw_r_u64(p);
    m->agree = ocw_r_u8(p);
    if (m->agree > 1) return OCW_E_MALFORMED;
    return r_done(p);
}
ocw_result ocw_encode_withdraw_dm_conversion(ocw_wbuf *w, uint16_t version, uint64_t channel_id) {
    size_t off = frame_begin(w, version, OCW_MSG_WITHDRAW_DM_CONVERSION);
    ocw_w_u64(w, channel_id);
    return frame_end(w, off);
}
ocw_result ocw_decode_withdraw_dm_conversion(ocw_rbuf *p, uint64_t *channel_id) {
    *channel_id = ocw_r_u64(p);
    return r_done(p);
}
ocw_result ocw_encode_dm_conversion(ocw_wbuf *w, uint16_t version, const ocw_dm_conversion *m) {
    if (m->count > OCW_MAX_GROUP_DM + 1) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_DM_CONVERSION);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->proposed_by);
    ocw_w_str(w, m->name);
    ocw_w_u16(w, m->count);
    for (uint16_t i = 0; i < m->count; i++) ocw_w_u64(w, m->agreed[i]);
    return frame_end(w, off);
}
ocw_result ocw_decode_dm_conversion(ocw_rbuf *p, ocw_dm_conversion *m) {
    m->channel_id = ocw_r_u64(p);
    m->proposed_by = ocw_r_u64(p);
    m->name = ocw_r_str(p);
    m->count = ocw_r_u16(p);
    if (m->count > OCW_MAX_GROUP_DM + 1 || m->name.len > OCW_MAX_CHANNEL_NAME) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < m->count; i++) m->agreed[i] = ocw_r_u64(p);
    return r_done(p);
}

/* ---- Apps (docs/details/APPS.md §9) ---- */

ocw_result ocw_encode_app_upload(ocw_wbuf *w, uint16_t version, const ocw_app_upload *m) {
    if (m->data.len > OCW_APP_PIECE || m->total > OCW_APP_PACKAGE_MAX || (uint64_t)m->offset + m->data.len > m->total)
        return OCW_E_TOO_LARGE;
    size_t off = frame_begin(w, version, OCW_MSG_APP_UPLOAD);
    ocw_w_u32(w, m->total);
    ocw_w_u32(w, m->offset);
    ocw_w_bytes(w, m->data);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_upload(ocw_rbuf *p, ocw_app_upload *m) {
    m->total = ocw_r_u32(p);
    m->offset = ocw_r_u32(p);
    m->data = ocw_r_bytes(p);
    if (p->underflow) return r_done(p);
    if (m->total > OCW_APP_PACKAGE_MAX || m->data.len > OCW_APP_PIECE || (uint64_t)m->offset + m->data.len > m->total)
        return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_list_apps(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_LIST_APPS);
    return frame_end(w, off);
}

static void w_app_info(ocw_wbuf *w, const ocw_app_info *m);
static ocw_result r_app_info(ocw_rbuf *p, ocw_app_info *m);

ocw_result ocw_encode_app_info(ocw_wbuf *w, uint16_t version, const ocw_app_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_INFO);
    w_app_info(w, m);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_info(ocw_rbuf *p, ocw_app_info *m) {
    if (r_app_info(p, m) != OCW_OK) return OCW_E_MALFORMED;
    return r_done(p);
}

static void w_app_info(ocw_wbuf *w, const ocw_app_info *m) {
    ocw_w_u64(w, m->id);
    ocw_w_u8(w, m->pending);
    ocw_w_u8(w, m->update);
    ocw_w_u8(w, m->runtime_on);
    ocw_w_str(w, m->app_key);
    ocw_w_str(w, m->name);
    ocw_w_str(w, m->version);
    ocw_w_str(w, m->installed_version);
    ocw_w_str(w, m->manifest);
    ocw_w_str(w, m->signer);
    ocw_w_u64(w, m->bot_user_id);
    ocw_w_u64(w, m->by);
    ocw_w_u64(w, m->at_ms);
    ocw_w_u64(w, m->quarantined_at_ms);
    ocw_w_str(w, m->secrets_set);
    ocw_w_u8(w, m->hook_set);
}

static ocw_result r_app_info(ocw_rbuf *p, ocw_app_info *m) {
    m->id = ocw_r_u64(p);
    m->pending = ocw_r_u8(p);
    m->update = ocw_r_u8(p);
    m->runtime_on = ocw_r_u8(p);
    m->app_key = ocw_r_str(p);
    m->name = ocw_r_str(p);
    m->version = ocw_r_str(p);
    m->installed_version = ocw_r_str(p);
    m->manifest = ocw_r_str(p);
    m->signer = ocw_r_str(p);
    m->bot_user_id = ocw_r_u64(p);
    m->by = ocw_r_u64(p);
    m->at_ms = ocw_r_u64(p);
    m->quarantined_at_ms = ocw_r_u64(p);
    m->secrets_set = ocw_r_str(p);
    m->hook_set = ocw_r_u8(p);
    if (!p->underflow && (m->pending > 1 || m->update > 1 || m->runtime_on > 1 || m->hook_set > 1)) return OCW_E_MALFORMED;
    return OCW_OK;
}

ocw_result ocw_encode_apps_end(ocw_wbuf *w, uint16_t version, const ocw_apps_end *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APPS_END);
    ocw_w_u16(w, m->count);
    return frame_end(w, off);
}

ocw_result ocw_decode_apps_end(ocw_rbuf *p, ocw_apps_end *m) {
    m->count = ocw_r_u16(p);
    return r_done(p);
}

ocw_result ocw_encode_decide_app(ocw_wbuf *w, uint16_t version, const ocw_decide_app *m) {
    size_t off = frame_begin(w, version, OCW_MSG_DECIDE_APP);
    ocw_w_u64(w, m->pending_id);
    ocw_w_u8(w, m->approve);
    return frame_end(w, off);
}

ocw_result ocw_decode_decide_app(ocw_rbuf *p, ocw_decide_app *m) {
    m->pending_id = ocw_r_u64(p);
    m->approve = ocw_r_u8(p);
    if (!p->underflow && m->approve > 1) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_uninstall_app(ocw_wbuf *w, uint16_t version, const ocw_uninstall_app *m) {
    size_t off = frame_begin(w, version, OCW_MSG_UNINSTALL_APP);
    ocw_w_u64(w, m->install_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_uninstall_app(ocw_rbuf *p, ocw_uninstall_app *m) {
    m->install_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_app_secrets(ocw_wbuf *w, uint16_t version, const ocw_app_secrets *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_SECRETS);
    ocw_w_u64(w, m->install_id);
    ocw_w_str(w, m->bot_token);
    ocw_w_str(w, m->app_level_token);
    ocw_w_str(w, m->signing_secret);
    ocw_w_str(w, m->client_secret);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_secrets(ocw_rbuf *p, ocw_app_secrets *m) {
    m->install_id = ocw_r_u64(p);
    m->bot_token = ocw_r_str(p);
    m->app_level_token = ocw_r_str(p);
    m->signing_secret = ocw_r_str(p);
    m->client_secret = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_rotate_app_client_secret(ocw_wbuf *w, uint16_t version, const ocw_rotate_app_client_secret *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ROTATE_APP_CLIENT_SECRET);
    ocw_w_u64(w, m->install_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_rotate_app_client_secret(ocw_rbuf *p, ocw_rotate_app_client_secret *m) {
    m->install_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_set_app_runtime(ocw_wbuf *w, uint16_t version, const ocw_set_app_runtime *m) {
    size_t off = frame_begin(w, version, OCW_MSG_SET_APP_RUNTIME);
    ocw_w_u64(w, m->install_id);
    ocw_w_u8(w, m->on);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_app_runtime(ocw_rbuf *p, ocw_set_app_runtime *m) {
    m->install_id = ocw_r_u64(p);
    m->on = ocw_r_u8(p);
    if (!p->underflow && m->on > 1) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_delegate(ocw_wbuf *w, uint16_t version, const ocw_app_delegate *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_DELEGATE);
    ocw_w_u8(w, m->op);
    ocw_w_str(w, m->text);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_delegate(ocw_rbuf *p, ocw_app_delegate *m) {
    m->op = ocw_r_u8(p);
    m->text = ocw_r_str(p);
    if (!p->underflow && m->op > OCW_APP_DELEGATE_REMOVE) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_delegates(ocw_wbuf *w, uint16_t version, const ocw_app_delegates *m) {
    uint16_t n = m->count > OCW_APP_DELEGATES_MAX ? OCW_APP_DELEGATES_MAX : m->count;
    size_t off = frame_begin(w, version, OCW_MSG_APP_DELEGATES);
    ocw_w_u16(w, n);
    for (uint16_t i = 0; i < n; i++) {
        ocw_w_str(w, m->entries[i].fingerprint);
        ocw_w_u64(w, m->entries[i].added_ms);
        ocw_w_u8(w, m->entries[i].trusted);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_app_delegates(ocw_rbuf *p, ocw_app_delegate_entry *entries, uint16_t cap, uint16_t *out_count) {
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    if (count > OCW_APP_DELEGATES_MAX) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_app_delegate_entry e;
        e.fingerprint = ocw_r_str(p);
        e.added_ms = ocw_r_u64(p);
        e.trusted = ocw_r_u8(p);
        if (i < cap) entries[i] = e;
    }
    return r_done(p);
}

ocw_result ocw_encode_app_refused(ocw_wbuf *w, uint16_t version, const ocw_app_refused *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_REFUSED);
    ocw_w_str(w, m->reason);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_refused(ocw_rbuf *p, ocw_app_refused *m) {
    m->reason = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_app_code(ocw_wbuf *w, uint16_t version, const ocw_app_code *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_CODE);
    ocw_w_u8(w, m->op);
    ocw_w_str(w, m->code);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_code(ocw_rbuf *p, ocw_app_code *m) {
    m->op = ocw_r_u8(p);
    m->code = ocw_r_str(p);
    if (!p->underflow && m->op > OCW_APP_CODE_DECLINE) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_code_info(ocw_wbuf *w, uint16_t version, const ocw_app_code_info *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_CODE_INFO);
    ocw_w_str(w, m->code);
    ocw_w_str(w, m->redirect);
    w_app_info(w, &m->app);
    ocw_w_str(w, m->user_scope);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_code_info(ocw_rbuf *p, ocw_app_code_info *m) {
    m->code = ocw_r_str(p);
    m->redirect = ocw_r_str(p);
    if (r_app_info(p, &m->app) != OCW_OK) return OCW_E_MALFORMED;
    m->user_scope = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_ephemeral(ocw_wbuf *w, uint16_t version, const ocw_ephemeral *m) {
    if (m->body.len + m->blocks.len > OCW_MAX_BODY_SIZE) return OCW_E_TOO_LARGE;   /* one frame holds both */
    size_t off = frame_begin(w, version, OCW_MSG_EPHEMERAL);
    ocw_w_u64(w, m->ephemeral_id);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->author_id);
    ocw_w_u64(w, m->server_time);
    ocw_w_u64(w, m->thread_root);
    ocw_w_str(w, m->author_name);
    ocw_w_str(w, m->author_icon);
    ocw_w_str(w, m->body);
    ocw_w_str(w, m->blocks);
    return frame_end(w, off);
}

ocw_result ocw_decode_ephemeral(ocw_rbuf *p, ocw_ephemeral *m) {
    m->ephemeral_id = ocw_r_u64(p);
    m->channel_id = ocw_r_u64(p);
    m->author_id = ocw_r_u64(p);
    m->server_time = ocw_r_u64(p);
    m->thread_root = ocw_r_u64(p);
    m->author_name = ocw_r_str(p);
    m->author_icon = ocw_r_str(p);
    if (m->author_icon.len > OCW_AUTHOR_ICON_MAX) return OCW_E_MALFORMED;
    m->body = ocw_r_str(p);
    m->blocks = ocw_r_str(p);
    if (!p->underflow && m->body.len + m->blocks.len > OCW_MAX_BODY_SIZE) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_commands_get(ocw_wbuf *w, uint16_t version, const ocw_app_commands_get *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_COMMANDS_GET);
    ocw_w_u64(w, m->channel_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_commands_get(ocw_rbuf *p, ocw_app_commands_get *m) {
    m->channel_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_app_commands(ocw_wbuf *w, uint16_t version, const ocw_app_commands *m) {
    uint16_t n = m->count > OCW_APP_COMMANDS_MAX ? OCW_APP_COMMANDS_MAX : m->count;
    size_t off = frame_begin(w, version, OCW_MSG_APP_COMMANDS);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u16(w, n);
    for (uint16_t i = 0; i < n; i++) {
        const ocw_app_command_entry *e = &m->entries[i];
        ocw_w_u64(w, e->install_id);
        ocw_w_u64(w, e->bot_user_id);
        ocw_w_u8(w, e->kind);
        ocw_w_u8(w, e->alias);
        ocw_w_u8(w, e->channel_scoped);
        ocw_w_str(w, e->app_key);
        ocw_w_str(w, e->app_name);
        ocw_w_str(w, e->name);
        ocw_w_str(w, e->callback_id);
        ocw_w_str(w, e->description);
        ocw_w_str(w, e->usage_hint);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_app_commands(ocw_rbuf *p, uint64_t *channel_id, ocw_app_command_entry *entries, uint16_t cap, uint16_t *out_count) {
    *channel_id = ocw_r_u64(p);
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    if (count > OCW_APP_COMMANDS_MAX) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_app_command_entry e;
        e.install_id = ocw_r_u64(p);
        e.bot_user_id = ocw_r_u64(p);
        e.kind = ocw_r_u8(p);
        e.alias = ocw_r_u8(p);
        e.channel_scoped = ocw_r_u8(p);
        e.app_key = ocw_r_str(p);
        e.app_name = ocw_r_str(p);
        e.name = ocw_r_str(p);
        e.callback_id = ocw_r_str(p);
        e.description = ocw_r_str(p);
        e.usage_hint = ocw_r_str(p);
        if (!p->underflow && e.kind > OCW_APP_RUN_MESSAGE) return OCW_E_MALFORMED;
        if (i < cap) entries[i] = e;
    }
    return r_done(p);
}

ocw_result ocw_encode_app_run(ocw_wbuf *w, uint16_t version, const ocw_app_run *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_RUN);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->thread_root);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->install_id);
    ocw_w_u8(w, m->kind);
    ocw_w_str(w, m->text);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_run(ocw_rbuf *p, ocw_app_run *m) {
    m->channel_id = ocw_r_u64(p);
    m->thread_root = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->install_id = ocw_r_u64(p);
    m->kind = ocw_r_u8(p);
    m->text = ocw_r_str(p);
    if (!p->underflow && (m->kind > OCW_APP_RUN_MESSAGE || m->text.len > OCW_MAX_BODY_SIZE)) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_message_blocks(ocw_wbuf *w, uint16_t version, const ocw_message_blocks *m) {
    if (m->blocks.len > OCW_BLOCKS_MAX) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_MESSAGE_BLOCKS);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_lstr(w, m->blocks);
    return frame_end(w, off);
}

ocw_result ocw_decode_message_blocks(ocw_rbuf *p, ocw_message_blocks *m) {
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->blocks = ocw_r_lstr(p);
    if (!p->underflow && m->blocks.len > OCW_BLOCKS_MAX) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_action(ocw_wbuf *w, uint16_t version, const ocw_app_action *m) {
    if (m->value.len > OCW_BLOCKS_MAX) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_APP_ACTION);
    ocw_w_u8(w, m->surface);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->view_id);
    ocw_w_u16(w, m->block);
    ocw_w_u16(w, (uint16_t)m->el);
    ocw_w_lstr(w, m->value);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_action(ocw_rbuf *p, ocw_app_action *m) {
    m->surface = ocw_r_u8(p);
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->view_id = ocw_r_u64(p);
    m->block = ocw_r_u16(p);
    m->el = (int16_t)ocw_r_u16(p);
    m->value = ocw_r_lstr(p);
    if (!p->underflow && (m->surface > OCW_APP_SURFACE_VIEW || m->el < -1 || m->value.len > OCW_BLOCKS_MAX)) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_options_get(ocw_wbuf *w, uint16_t version, const ocw_app_options_get *m) {
    if (m->query.len > 2000) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_APP_OPTIONS_GET);
    ocw_w_u32(w, m->request);
    ocw_w_u8(w, m->surface);
    ocw_w_u64(w, m->channel_id);
    ocw_w_u64(w, m->message_id);
    ocw_w_u64(w, m->view_id);
    ocw_w_u16(w, m->block);
    ocw_w_u16(w, (uint16_t)m->el);
    ocw_w_str(w, m->query);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_options_get(ocw_rbuf *p, ocw_app_options_get *m) {
    m->request = ocw_r_u32(p);
    m->surface = ocw_r_u8(p);
    m->channel_id = ocw_r_u64(p);
    m->message_id = ocw_r_u64(p);
    m->view_id = ocw_r_u64(p);
    m->block = ocw_r_u16(p);
    m->el = (int16_t)ocw_r_u16(p);
    m->query = ocw_r_str(p);
    if (!p->underflow && (m->surface > OCW_APP_SURFACE_VIEW || m->el < -1 || m->query.len > 2000)) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_options(ocw_wbuf *w, uint16_t version, const ocw_app_options *m) {
    if (m->options.len > OCW_BLOCKS_MAX || m->error.len > 400) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_APP_OPTIONS);
    ocw_w_u32(w, m->request);
    ocw_w_lstr(w, m->options);
    ocw_w_str(w, m->error);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_options(ocw_rbuf *p, ocw_app_options *m) {
    m->request = ocw_r_u32(p);
    m->options = ocw_r_lstr(p);
    m->error = ocw_r_str(p);
    if (!p->underflow && (m->options.len > OCW_BLOCKS_MAX || m->error.len > 400)) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_view(ocw_wbuf *w, uint16_t version, const ocw_app_view *m) {
    if (m->view.len > OCW_BLOCKS_MAX || m->errors.len > OCW_BLOCKS_MAX) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_APP_VIEW);
    ocw_w_u8(w, m->op);
    ocw_w_u64(w, m->view_id);
    ocw_w_u64(w, m->install_id);
    ocw_w_u64(w, m->bot_user_id);
    ocw_w_str(w, m->app_name);
    ocw_w_lstr(w, m->view);
    ocw_w_lstr(w, m->errors);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_view(ocw_rbuf *p, ocw_app_view *m) {
    m->op = ocw_r_u8(p);
    m->view_id = ocw_r_u64(p);
    m->install_id = ocw_r_u64(p);
    m->bot_user_id = ocw_r_u64(p);
    m->app_name = ocw_r_str(p);
    m->view = ocw_r_lstr(p);
    m->errors = ocw_r_lstr(p);
    if (!p->underflow && (m->op < OCW_APP_VIEW_OPEN || m->op > OCW_APP_VIEW_HOME || m->view.len > OCW_BLOCKS_MAX ||
                          m->errors.len > OCW_BLOCKS_MAX)) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_view_submit(ocw_wbuf *w, uint16_t version, const ocw_app_view_submit *m) {
    if (m->values.len > OCW_BLOCKS_MAX) return OCW_E_MALFORMED;
    size_t off = frame_begin(w, version, OCW_MSG_APP_VIEW_SUBMIT);
    ocw_w_u64(w, m->view_id);
    ocw_w_u8(w, m->closed);
    ocw_w_lstr(w, m->values);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_view_submit(ocw_rbuf *p, ocw_app_view_submit *m) {
    m->view_id = ocw_r_u64(p);
    m->closed = ocw_r_u8(p);
    m->values = ocw_r_lstr(p);
    if (!p->underflow && (m->closed > 1 || m->values.len > OCW_BLOCKS_MAX)) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_home_get(ocw_wbuf *w, uint16_t version, const ocw_app_home_get *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_HOME_GET);
    ocw_w_u64(w, m->bot_user_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_home_get(ocw_rbuf *p, ocw_app_home_get *m) {
    m->bot_user_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_set_app_secret(ocw_wbuf *w, uint16_t version, const ocw_set_app_secret *m) {
    if (m->name.len > OCW_APP_SECRET_NAME_MAX || m->value.len > OCW_APP_SECRET_VALUE_MAX) return OCW_E_TOO_LARGE;
    size_t off = frame_begin(w, version, OCW_MSG_SET_APP_SECRET);
    ocw_w_u64(w, m->install_id);
    ocw_w_str(w, m->name);
    ocw_w_str(w, m->value);
    return frame_end(w, off);
}

ocw_result ocw_decode_set_app_secret(ocw_rbuf *p, ocw_set_app_secret *m) {
    m->install_id = ocw_r_u64(p);
    m->name = ocw_r_str(p);
    m->value = ocw_r_str(p);
    if (!p->underflow && (m->name.len == 0 || m->name.len > OCW_APP_SECRET_NAME_MAX || m->value.len > OCW_APP_SECRET_VALUE_MAX))
        return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_rotate_app_hook(ocw_wbuf *w, uint16_t version, const ocw_rotate_app_hook *m) {
    size_t off = frame_begin(w, version, OCW_MSG_ROTATE_APP_HOOK);
    ocw_w_u64(w, m->install_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_rotate_app_hook(ocw_rbuf *p, ocw_rotate_app_hook *m) {
    m->install_id = ocw_r_u64(p);
    return r_done(p);
}

ocw_result ocw_encode_app_hook(ocw_wbuf *w, uint16_t version, const ocw_app_hook *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_HOOK);
    ocw_w_u64(w, m->install_id);
    ocw_w_str(w, m->url);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_hook(ocw_rbuf *p, ocw_app_hook *m) {
    m->install_id = ocw_r_u64(p);
    m->url = ocw_r_str(p);
    return r_done(p);
}

ocw_result ocw_encode_app_links_get(ocw_wbuf *w, uint16_t version, const ocw_app_links_get *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_LINKS_GET);
    ocw_w_u8(w, m->all);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_links_get(ocw_rbuf *p, ocw_app_links_get *m) {
    m->all = ocw_r_u8(p);
    if (!p->underflow && m->all > 1) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_links(ocw_wbuf *w, uint16_t version, const ocw_app_links *m) {
    uint16_t n = m->count > OCW_APP_LINKS_MAX ? OCW_APP_LINKS_MAX : m->count;
    size_t off = frame_begin(w, version, OCW_MSG_APP_LINKS);
    ocw_w_u8(w, m->all);
    ocw_w_u16(w, n);
    for (uint16_t i = 0; i < n; i++) {
        const ocw_app_link_entry *e = &m->entries[i];
        ocw_w_u64(w, e->install_id);
        ocw_w_u64(w, e->user_id);
        ocw_w_u64(w, e->at_ms);
        ocw_w_str(w, e->provider);
        ocw_w_str(w, e->app_name);
        ocw_w_str(w, e->user_name);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_app_links(ocw_rbuf *p, uint8_t *all, ocw_app_link_entry *entries, uint16_t cap, uint16_t *out_count) {
    *all = ocw_r_u8(p);
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    if (p->underflow) return r_done(p);
    if (count > OCW_APP_LINKS_MAX || *all > 1) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_app_link_entry e;
        e.install_id = ocw_r_u64(p);
        e.user_id = ocw_r_u64(p);
        e.at_ms = ocw_r_u64(p);
        e.provider = ocw_r_str(p);
        e.app_name = ocw_r_str(p);
        e.user_name = ocw_r_str(p);
        if (i < cap) entries[i] = e;
    }
    return r_done(p);
}

ocw_result ocw_encode_app_link_revoke(ocw_wbuf *w, uint16_t version, const ocw_app_link_revoke *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_LINK_REVOKE);
    ocw_w_u64(w, m->install_id);
    ocw_w_u64(w, m->user_id);
    ocw_w_str(w, m->provider);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_link_revoke(ocw_rbuf *p, ocw_app_link_revoke *m) {
    m->install_id = ocw_r_u64(p);
    m->user_id = ocw_r_u64(p);
    m->provider = ocw_r_str(p);
    if (!p->underflow && (m->provider.len == 0 || m->provider.len > 63)) return OCW_E_MALFORMED;
    return r_done(p);
}

ocw_result ocw_encode_app_grants_get(ocw_wbuf *w, uint16_t version) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_GRANTS_GET);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_grants_get(ocw_rbuf *p) { return r_done(p); }

ocw_result ocw_encode_app_grants(ocw_wbuf *w, uint16_t version, const ocw_app_grants *m) {
    uint16_t n = m->count > OCW_APP_GRANTS_MAX ? OCW_APP_GRANTS_MAX : m->count;
    size_t off = frame_begin(w, version, OCW_MSG_APP_GRANTS);
    ocw_w_u16(w, n);
    for (uint16_t i = 0; i < n; i++) {
        const ocw_app_grant_entry *e = &m->entries[i];
        ocw_w_u64(w, e->install_id);
        ocw_w_u64(w, e->granted_ms);
        ocw_w_u64(w, e->used_ms);
        ocw_w_str(w, e->app_name);
        ocw_w_str(w, e->scopes);
    }
    return frame_end(w, off);
}

ocw_result ocw_decode_app_grants(ocw_rbuf *p, ocw_app_grant_entry *entries, uint16_t cap, uint16_t *out_count) {
    uint16_t count = ocw_r_u16(p);
    *out_count = count;
    if (p->underflow) return r_done(p);
    if (count > OCW_APP_GRANTS_MAX) return OCW_E_MALFORMED;
    for (uint16_t i = 0; i < count && !p->underflow; i++) {
        ocw_app_grant_entry e;
        e.install_id = ocw_r_u64(p);
        e.granted_ms = ocw_r_u64(p);
        e.used_ms = ocw_r_u64(p);
        e.app_name = ocw_r_str(p);
        e.scopes = ocw_r_str(p);
        if (i < cap) entries[i] = e;
    }
    if (count > cap) *out_count = cap;   /* what the reader holds, never more */
    return r_done(p);
}

ocw_result ocw_encode_app_grant_revoke(ocw_wbuf *w, uint16_t version, const ocw_app_grant_revoke *m) {
    size_t off = frame_begin(w, version, OCW_MSG_APP_GRANT_REVOKE);
    ocw_w_u64(w, m->install_id);
    return frame_end(w, off);
}

ocw_result ocw_decode_app_grant_revoke(ocw_rbuf *p, ocw_app_grant_revoke *m) {
    m->install_id = ocw_r_u64(p);
    if (!p->underflow && m->install_id == 0) return OCW_E_MALFORMED;
    return r_done(p);
}
