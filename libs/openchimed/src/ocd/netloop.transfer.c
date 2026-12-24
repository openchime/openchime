/* The event loop (netloop.h): attachments up and down (ARCH-69), previews,
 * exports and files. */

#include "ocd/netloop.priv.h"

static int export_open_blob(int ep, conn **conns, conn *c, const char *key, uint64_t bytes, uint32_t duration_ms);
static void preview_submit(uint64_t attachment_id, const char *storage_key, const char *mime);

__thread ocd_xferpool  *ocd_nl_xfers;   /* blob I/O off the net thread (ARCH-69) */

/* The export of a video message (ARCH-135): the codecs, injected before the
 * loop starts (a daemon built with EXPORT=1 passes the real ones, a test a
 * stub), and the worker, which exists only when the operator turned export on.
 * A request whose video is being exported waits here for the worker's answer;
 * a copy just made is kept a while, by key, so a request between the worker's
 * answer and its cache row is served rather than exported again. */
const ocd_export_codecs *ocd_nl_export_codecs;

__thread export_wait *ocd_nl_export_waits;

__thread uint64_t ocd_nl_export_req_seq;

__thread export_fresh *ocd_nl_export_fresh;

/* Release any transfer state on a connection and reset it. A still-open upload
 * writer is aborted (its staged bytes discarded), so an interrupted upload never
 * publishes a partial blob.
 *
 * Two rules make this safe now that blob I/O is asynchronous (ARCH-69):
 *
 *   1. If a job is in flight, the handle belongs to that job, not to us. The
 *      completion path finds the connection gone and releases it there.
 *      Aborting it here would be a double free — this is the sharp edge of the
 *      whole change, and it is why `in_flight` exists.
 *   2. Otherwise we own the handle, but must not release it inline: put_abort
 *      and get_close can both block on an S3 round trip, which is exactly what
 *      this work exists to keep off the net thread. So it goes to the pool as a
 *      fire-and-forget job (conn_id 0), which runs it and frees it with no
 *      result coming back. */
void ocd_nl_xfer_reset(conn_xfer *x) {
    if (x->drawing) x->drawing->stop = 1;          /* nobody wants it now; its result is stale */
    if (!x->in_flight) {
        if (x->bw) {
            ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_ABORT, 0);
            if (j) { j->bw = x->bw; ocd_xferpool_submit(ocd_nl_xfers, j); }
        }
        if (x->br) {
            ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_CLOSE, 0);
            if (j) { j->br = x->br; ocd_xferpool_submit(ocd_nl_xfers, j); }
        }
    }
    x->bw = NULL;
    x->br = NULL;
    if (x->sha) { mbedtls_sha256_free(x->sha); free(x->sha); x->sha = NULL; }
    free(x->dl_filename);
    free(x->dl_mime);
    free(x->up_name);
    free(x->up_mime);
    free(x->up_key);

    /* `in_flight` must SURVIVE the reset. It describes the connection, not the
     * transfer: a job is still out with a worker, and the memset below would
     * otherwise report the connection as idle. It would then un-pause, accept a
     * new UPLOAD_BEGIN, and put a second operation in flight — breaking the
     * one-op-per-transfer rule the whole design rests on, and ending in a
     * double abort of the same handle. Keeping the flag set holds the
     * connection paused until the outstanding completion lands, which then
     * clears it. */
    int outstanding = x->in_flight;
    uint32_t gen = x->gen;
    memset(x, 0, sizeof *x);
    x->in_flight = outstanding;
    x->gen = gen + 1;          /* whatever the ended transfer still has out is now stale */
}

/* Submit a job on behalf of the connection's transfer, and ask whether a result
 * answers the transfer now in progress (conn_xfer.gen). */
void ocd_nl_xfer_submit(ocd_dbwriter *dbw, const conn_xfer *x, ocd_job *j) {
    j->gen = x->gen;
    ocd_dbwriter_submit(dbw, j);
}

int ocd_nl_xfer_current(const conn_xfer *x, const ocd_dbres *r) { return r->gen == x->gen; }

/* An export the worker finished (ARCH-135): record the copy, then start every
 * connection that was waiting for it. A waiter whose connection has gone, or
 * which moved on to something else, is simply dropped. */
/* Exports waiting for memory, by attachment: someone who asks while one
 * waits is told so too (heavy_budget.h). */
#define EXPORT_QUEUED_MAX 32
static uint64_t g_exp_queued[EXPORT_QUEUED_MAX];
static int      g_n_exp_queued;

static int export_queued_at(uint64_t aid) {
    for (int i = 0; i < g_n_exp_queued; i++) if (g_exp_queued[i] == aid) return i;
    return -1;
}

void ocd_nl_deliver_export_results(int ep, conn **conns, ocd_dbwriter *dbw) {
    ocd_export_result res;
    while (ocd_nl_export && ocd_export_worker_next_result(ocd_nl_export, &res)) {
        int qi = export_queued_at(res.attachment_id);
        if (res.status == OCD_EXPORT_QUEUED) {
            if (qi < 0 && g_n_exp_queued < EXPORT_QUEUED_MAX) g_exp_queued[g_n_exp_queued++] = res.attachment_id;
            /* It waits for memory: each who asked is told, and keeps waiting. */
            for (size_t i = 0; i < res.n_req; i++)
                for (export_wait *wt = ocd_nl_export_waits; wt; wt = wt->next) {
                    if (wt->req_id != res.req_ids[i]) continue;
                    conn *c = ocd_nl_find_by_id(conns, wt->conn_id);
                    if (c) ocd_nl_send_heavy_queued(ep, conns, c, OCW_HEAVY_KIND_EXPORT, wt->attachment_id);
                }
            ocd_export_result_free(&res);
            continue;
        }
        if (qi >= 0) g_exp_queued[qi] = g_exp_queued[--g_n_exp_queued];   /* done waiting */
        if (res.status == OCD_EXPORT_OK) {
            ocd_job *sj = ocd_job_new(OCD_JOB_EXPORT_STORE, 0);
            if (sj) {
                sj->attachment_id = res.attachment_id;
                sj->exp_version = strdup(ocd_nl_export_codecs->version);
                sj->exp_blob_key = strdup(res.key);
                sj->exp_bytes = res.bytes;
                sj->exp_duration_ms = res.duration_ms;
                ocd_dbwriter_submit(dbw, sj);
            }
            export_fresh *f = calloc(1, sizeof *f);
            if (f) {                                   /* held until its row is surely written */
                f->attachment_id = res.attachment_id;
                f->bytes = res.bytes;
                f->duration_ms = res.duration_ms;
                f->at_ms = ocd_nl_now_ms();
                snprintf(f->key, sizeof f->key, "%s", res.key);
                f->next = ocd_nl_export_fresh;
                ocd_nl_export_fresh = f;
            }
        } else if (res.status == OCD_EXPORT_FAILED) {
            fprintf(stderr, "export: attachment %llu failed: %s\n", (unsigned long long)res.attachment_id, res.reason);
        }
        for (size_t i = 0; i < res.n_req; i++) {
            export_wait **link = &ocd_nl_export_waits;
            while (*link && (*link)->req_id != res.req_ids[i]) link = &(*link)->next;
            export_wait *wt = *link;
            if (!wt) continue;
            *link = wt->next;
            conn *c = ocd_nl_find_by_id(conns, wt->conn_id);
            if (c && c->xfer.state == XFER_EXPORT_AWAIT_RENDER && c->xfer.export &&
                c->xfer.attachment_id == wt->attachment_id) {
                int fd = c->fd;
                if (res.status == OCD_EXPORT_OK) {
                    c->xfer.state = XFER_NONE;              /* export_open_blob sets the next one */
                    export_open_blob(ep, conns, c, res.key, res.bytes, res.duration_ms);
                } else {
                    ocd_nl_send_transfer_error(c, wt->attachment_id,
                                        res.status == OCD_EXPORT_NOT_VIDEO ? OCW_ERR_MEDIA_INVALID : OCW_ERR_INTERNAL);
                    if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
                }
            }
            free(wt);
        }
        ocd_export_result_free(&res);
    }
}

/* HEAVY_QUEUED to `c`: what it asked for waits for the daemon's memory. */
void ocd_nl_send_heavy_queued(int ep, conn **conns, conn *c, uint8_t kind, uint64_t id) {
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_heavy_queued m = { kind, id };
    int fd = c->fd;
    if (ocw_encode_heavy_queued(&w, OCW_PROTOCOL_VERSION, &m) != OCW_OK) return;
    ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
    if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
}

/* EDIT_SNIPPET (REQ-226): the uploader's new text put on the message. */
int ocd_nl_frame_edit_snippet(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_edit_snippet es;
    if (ocw_decode_edit_snippet(&p, &es) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_EDIT_SNIPPET, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id; j->message_id = es.message_id; j->attachment_id = es.attachment_id;
    j->snip_new_id = es.new_attachment_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* A snippet edited: the conversation is told, the new entry where the old one
 * stood -- the one edited last, which is this edit's. */
void ocd_nl_result_snippet_edited(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_attach_entry ents[OCW_MAX_ATTACH];
    uint16_t n = ocd_nl_fill_attach_entries(ents, r->attach, r->n_attach);
    int at = -1;
    for (uint16_t i = 0; i < n; i++)
        if (ents[i].media_kind == OCW_MEDIA_SNIPPET && (at < 0 || ents[i].edited_at_ms > ents[at].edited_at_ms)) at = i;
    if (at < 0) return;
    ocw_snippet_edited se = { r->message_id, r->channel_id, r->attachment_id, ents[at] };
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (ocw_encode_snippet_edited(&w, OCW_PROTOCOL_VERSION, &se) == OCW_OK)
        ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, w.len);
}

/* A connection that goes away while its export is being made leaves no waiter
 * behind: the export still finishes and is cached, it simply has nobody to send to. */
void ocd_nl_export_drop_waiters(uint64_t conn_id) {
    export_wait **link = &ocd_nl_export_waits;
    while (*link) {
        export_wait *wt = *link;
        if (wt->conn_id == conn_id) { *link = wt->next; free(wt); continue; }
        link = &wt->next;
    }
}


/* Fill an on-wire attachment-entry array from the DB's attachment metadata
 * (REQ-140). Returns the count written (capped at OCW_MAX_ATTACH). Shared by the
 * BROADCAST and THREAD_REPLY encoders so every recipient — live or via backfill/
 * thread listing — sees the attachments inline. */
uint16_t ocd_nl_fill_attach_entries(ocw_attach_entry *out, const ocd_attach_meta *att, size_t n) {
    if (n > OCW_MAX_ATTACH) n = OCW_MAX_ATTACH;
    for (size_t i = 0; i < n; i++) {
        out[i].id = att[i].id;
        out[i].filename = ocw_slice_str(att[i].filename ? att[i].filename : "");
        out[i].mime = ocw_slice_str(att[i].mime ? att[i].mime : "");
        out[i].size = att[i].size;
        out[i].reclaimed = att[i].reclaimed;
        out[i].media_kind = att[i].media_kind;
        out[i].duration_ms = att[i].duration_ms;
        out[i].width = att[i].width;
        out[i].height = att[i].height;
        out[i].poster_id = att[i].poster_id;
        out[i].transcript_id = att[i].transcript_id;
        out[i].title = ocw_slice_str(att[i].title ? att[i].title : "");
        out[i].language = ocw_slice_str(att[i].language ? att[i].language : "");
        out[i].alt = ocw_slice_str(att[i].alt ? att[i].alt : "");
        out[i].edited_at_ms = att[i].edited_at;
    }
    return (uint16_t)n;
}

static void preview_submit(uint64_t attachment_id, const char *storage_key, const char *mime);

/* Non-fatal transfer error carrying the attachment id in `context` (8 bytes,
 * big-endian) so the client can correlate, then reset the transfer. Returns
 * ocd_nl_out_append's result (0 keep, -1 buffer full -> caller closes). */
int ocd_nl_send_transfer_error(conn *c, uint64_t aid, uint16_t code) {
    /* For a rendering the id in `context` is the message's, which is what the
     * client asked by and the only id it knows. */
    if (c->xfer.audio && c->xfer.audio_message_id) aid = c->xfer.audio_message_id;
    uint8_t ctxb[8];
    for (int i = 0; i < 8; i++) ctxb[i] = (uint8_t)(aid >> (56 - 8 * i));
    uint8_t tmp[96]; ocw_wbuf w; ocw_wbuf_init(&w, tmp, sizeof tmp);
    ocw_slice ctx = { ctxb, 8 };
    ocw_error e = { code, 0, ctx, ocw_slice_str("transfer error") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    int rc = ocd_nl_out_append(c, tmp, w.len);
    ocd_nl_xfer_reset(&c->xfer);
    return rc;
}

/* The export of a video message is refused by name and the connection stays
 * open: not built in, turned off, or busy (ARCH-135). Nothing was started, so a
 * download already running on the connection is left alone, as tts_refuse. */
static int export_refuse(conn *c, uint64_t attachment_id, uint16_t code) {
    uint8_t ctxb[8];
    for (int i = 0; i < 8; i++) ctxb[i] = (uint8_t)(attachment_id >> (56 - 8 * i));
    uint8_t tmp[96]; ocw_wbuf w; ocw_wbuf_init(&w, tmp, sizeof tmp);
    ocw_error e = { code, 0, { ctxb, 8 }, ocw_slice_str("transfer error") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    return ocd_nl_out_append(c, tmp, w.len);
}

/* Start streaming a stored copy: open the blob, then EXPORT_INFO and the pump,
 * exactly as an attachment download does (ARCH-69). -1 if the connection was
 * told about a failure instead. */
static int export_open_blob(int ep, conn **conns, conn *c, const char *key, uint64_t bytes, uint32_t duration_ms) {
    conn_xfer *x = &c->xfer;
    ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_OPEN_R, c->conn_id);
    if (!j || !key || !(j->key = strdup(key))) {
        ocd_xfer_job_free(j);
        int fd = c->fd;
        ocd_nl_send_transfer_error(c, x->attachment_id, OCW_ERR_INTERNAL);
        if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
        return -1;
    }
    j->attachment_id = x->attachment_id;
    x->export_duration_ms = duration_ms;
    x->remaining = bytes;
    x->next_seq = 0;
    x->state = XFER_DOWN_AWAIT_OPEN;
    x->in_flight = 1;
    ocd_xferpool_submit(ocd_nl_xfers, j);
    ocd_nl_update_interest(ep, c);
    return 0;
}

/* A copy the worker just made, if one is held for `attachment_id`; the stale
 * ones are let go on the way. */
static const export_fresh *export_fresh_find(uint64_t attachment_id) {
    uint64_t now = ocd_nl_now_ms();
    export_fresh **link = &ocd_nl_export_fresh;
    const export_fresh *hit = NULL;
    while (*link) {
        export_fresh *f = *link;
        if (now - f->at_ms > EXPORT_FRESH_MS) { *link = f->next; free(f); continue; }
        if (f->attachment_id == attachment_id && !hit) hit = f;
        link = &f->next;
    }
    return hit;
}

/* Ask the pool for the next slice of the blob, if the output buffer has room.
 * The read completes asynchronously; xfer_read_done appends the chunk and calls
 * back in here, so the loop is driven by completions rather than by a blocking
 * read on the net thread (ARCH-69). Backpressure is unchanged in spirit: while
 * the output buffer is above the soft cap we simply don't ask for more, and the
 * EPOLLOUT drain calls us again once it empties. */
void ocd_nl_download_pump(conn *c) {
    if (c->wa) { ocd_nl_webapi_pump(c); return; }   /* a file over HTTP: its bytes alone */
    conn_xfer *x = &c->xfer;
    if (x->state != XFER_DOWN_ACTIVE || x->in_flight) return;
    if (c->bf_n || c->dq_len) return;   /* after the backfill, in order (BF_SLICE) */
    if (x->remaining == 0) {
        ocw_wbuf w; ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        if (x->audio) {
            ocw_audio_end ae = { x->audio_message_id };
            ocw_encode_audio_end(&w, OCW_PROTOCOL_VERSION, &ae);
        } else if (x->export) {
            ocw_export_end ee = { x->attachment_id };
            ocw_encode_export_end(&w, OCW_PROTOCOL_VERSION, &ee);
        } else if (x->preview) {
            ocw_preview_end pe = { x->attachment_id, x->preview };
            ocw_encode_preview_end(&w, OCW_PROTOCOL_VERSION, &pe);
        } else {
            ocw_download_end de = { x->attachment_id };
            ocw_encode_download_end(&w, OCW_PROTOCOL_VERSION, &de);
        }
        ocd_nl_out_append(c, ocd_nl_enc, w.len);
        /* Closing can block on S3, so hand it to the pool and forget it. */
        if (x->br) {
            ocd_xfer_job *cl = ocd_xfer_job_new(OCD_XFER_CLOSE, 0);
            if (cl) { cl->br = x->br; ocd_xferpool_submit(ocd_nl_xfers, cl); }
            x->br = NULL;
        }
        /* Ended whole: reset as an ended transfer is, not just marked idle. A
         * flag left behind (preview, export, audio) would send the next
         * download on this connection as that kind, which nobody reads:
         * a thumbnail's preview, then the picture's own download, never ended. */
        ocd_nl_xfer_reset(x);
        return;
    }
    if (ocd_nl_pending_out(c) >= DOWNLOAD_SOFT_CAP) return;  /* resumed by WRITTEN */
    size_t want = x->remaining < OCW_ATTACH_CHUNK_SIZE ? (size_t)x->remaining : OCW_ATTACH_CHUNK_SIZE;
    ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_READ, c->conn_id);
    if (!j) return;
    j->br = x->br;
    j->attachment_id = x->attachment_id;
    j->len = want;
    j->data = malloc(want);
    if (!j->data) { ocd_xfer_job_free(j); return; }
    x->in_flight = 1;
    ocd_xferpool_submit(ocd_nl_xfers, j);
}

int ocd_nl_frame_attach_media_set(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_attach_media_set ms;
    if (ocw_decode_attach_media_set(&p, &ms) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_MEDIA_SET, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->attachment_id = ms.attachment_id;
    j->att_size = ocd_nl_max_video;
    j->media_kind = ms.media_kind;
    j->media_duration_ms = ms.duration_ms;
    j->media_width = ms.width;
    j->media_height = ms.height;
    j->media_poster_id = ms.poster_id;
    if (ms.media_kind == OCW_MEDIA_VIDEO_MESSAGE && ms.transcript_id) {
        /* Its transcript: the upload, and its text for search. */
        j->media_transcript_id = ms.transcript_id;
        j->snip_text = malloc(ms.transcript.len + 1);
        if (!j->snip_text) { ocd_job_free(j); return -1; }
        if (ms.transcript.len) memcpy(j->snip_text, ms.transcript.ptr, ms.transcript.len);
        j->snip_text[ms.transcript.len] = '\0';
        j->snip_text_len = ms.transcript.len;
    }
    if (ms.media_kind == OCW_MEDIA_SNIPPET) {
        j->att_size = OCW_SNIPPET_MAX_SIZE;
        j->snip_title = ocd_nl_slice_dup(ms.title);
        j->snip_lang  = ocd_nl_slice_dup(ms.language);
        j->snip_text  = malloc(ms.text.len + 1);
        if (j->snip_text) {
            if (ms.text.len) memcpy(j->snip_text, ms.text.ptr, ms.text.len);
            j->snip_text[ms.text.len] = '\0';
        }
        j->snip_text_len = ms.text.len;
        if (!j->snip_title || !j->snip_lang || !j->snip_text) { ocd_job_free(j); return -1; }
    }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

int ocd_nl_frame_list_files(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_list_files lf;
    if (ocw_decode_list_files(&p, &lf) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_FILES, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = lf.channel_id;   /* 0 = every channel I can read */
    j->files_before_ms = lf.before_ms;
    j->files_before_id = lf.before_id;
    j->files_name = ocd_nl_slice_dup(lf.name);      /* as of 66 */
    if (!j->files_name) { ocd_job_free(j); return -1; }
    j->files_folder_id = lf.folder_id;   /* a folder of mine (REQ-143), in place of the channel */
    j->files_uploader = lf.uploader_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* A person's own file folders (REQ-143): the list, a change to one, a file in
 * or out. */
int ocd_nl_frame_file_folders(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen;
    ocd_job *j = NULL;
    if (hdr.msg_type == OCW_MSG_LIST_FILE_FOLDERS) {
        j = ocd_job_new(OCD_JOB_LIST_FILE_FOLDERS, c->conn_id);
    } else if (hdr.msg_type == OCW_MSG_SET_FILE_FOLDER) {
        ocw_set_file_folder sf;
        if (ocw_decode_set_file_folder(&p, &sf) != OCW_OK) return -1;
        j = ocd_job_new(OCD_JOB_SET_FILE_FOLDER, c->conn_id);
        if (!j) return -1;
        j->fld_op = sf.op; j->fld_id = sf.folder_id; j->fld_position = sf.position;
        /* One over the cap is kept, so the writer refuses it rather than this cutting it to fit. */
        size_t nl = sf.name.len < OCW_FOLDER_NAME_MAX + 1 ? sf.name.len : OCW_FOLDER_NAME_MAX + 1;
        j->fld_name = strndup((const char *)sf.name.ptr, nl);
        if (sf.name.len && memchr(sf.name.ptr, 0, nl)) { free(j->fld_name); j->fld_name = strdup(""); }
    } else {
        ocw_file_folder_item fi;
        if (ocw_decode_file_folder_item(&p, &fi) != OCW_OK) return -1;
        j = ocd_job_new(OCD_JOB_FILE_FOLDER_ITEM, c->conn_id);
        if (!j) return -1;
        j->fld_op = fi.op; j->fld_id = fi.folder_id; j->attachment_id = fi.attachment_id;
    }
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_file_folders(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    if (r->type == OCD_RES_FOLDER_ERR) {
        conn *c = ocd_nl_find_by_id(conns, r->conn_id);
        if (!c) return;
        ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("file folder refused") };
        if (ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e) == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        return;
    }
    ocw_file_folder_entry e[OCW_MAX_FOLDER_ROWS];
    uint16_t n = 0;
    for (size_t i = 0; i < r->n_folders && n < OCW_MAX_FOLDER_ROWS; i++, n++) {
        e[n].folder_id = r->folders[i].id;
        e[n].name = ocw_slice_str(r->folders[i].name ? r->folders[i].name : "");
        e[n].position = r->folders[i].position;
        e[n].count = r->folders[i].count;
        e[n].kind = r->folders[i].kind;
    }
    ocw_file_folders ff = { n, e, (uint16_t)r->n_starred, r->starred };
    if (ocw_encode_file_folders(&w, OCW_PROTOCOL_VERSION, &ff) != OCW_OK) return;
    if (!r->fld_push) {   /* the list, to the connection that asked */
        conn *c = ocd_nl_find_by_id(conns, r->conn_id);
        if (c) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
        return;
    }
    /* A change: every connection of theirs, the asker's among them. */
    for (conn *t = ocd_nl_user_head(r->user_id), *next; t; t = next) {
        next = t->u_next;
        ocd_nl_send_bytes(ep, conns, t->fd, ocd_nl_enc, w.len);
    }
}

/* Who can see a file (REQ-143): asked, and answered to the asker alone. */
int ocd_nl_frame_file_access(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_file_access fa;
    if (ocw_decode_file_access(&p, &fa) != OCW_OK) return -1;
    ocd_job *j = ocd_job_new(OCD_JOB_FILE_ACCESS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->attachment_id = fa.attachment_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_file_access(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_result rc;
    if (r->type == OCD_RES_FILE_ACCESS_ERR) {
        ocw_error e = { r->err_code, 0, { NULL, 0 }, ocw_slice_str("file access refused") };
        rc = ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    } else {
        ocw_file_access_info fi = { r->attachment_id, r->channel_id, r->fa_kind,
                                    ocw_slice_str(r->fa_name ? r->fa_name : ""), r->fa_members };
        rc = ocw_encode_file_access_info(&w, OCW_PROTOCOL_VERSION, &fi);
    }
    if (rc == OCW_OK) ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

int ocd_nl_frame_list_file_channels(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr; (void)p;
    ocd_job *j = ocd_job_new(OCD_JOB_LIST_FILE_CHANNELS, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

/* An image's description: at most OCW_ALT_TEXT_MAX bytes, and UTF-8. */
static int alt_ok(ocw_slice a) {
    if (a.len > OCW_ALT_TEXT_MAX) return 0;
    for (size_t i = 0; i < a.len;) {
        utf8proc_int32_t cp;
        utf8proc_ssize_t k = utf8proc_iterate((const utf8proc_uint8_t *)a.ptr + i, (utf8proc_ssize_t)(a.len - i), &cp);
        if (k <= 0) return 0;
        i += (size_t)k;
    }
    return 1;
}

int ocd_nl_frame_set_alt_text(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)frame; (void)flen; (void)hdr;
    ocw_set_alt_text sa;
    if (ocw_decode_set_alt_text(&p, &sa) != OCW_OK) return -1;
    if (!alt_ok(sa.alt)) {
        ocd_dbres r; memset(&r, 0, sizeof r);
        r.conn_id = c->conn_id; r.attachment_id = sa.attachment_id; r.err_code = OCW_ERR_MEDIA_INVALID;
        ocd_nl_result_alt_text_err(ep, conns, dbw, &r);
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_SET_ALT_TEXT, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->attachment_id = sa.attachment_id;
    j->alt = ocd_nl_slice_dup(sa.alt);
    if (!j->alt) { ocd_job_free(j); return -1; }
    ocd_dbwriter_submit(dbw, j);
    return FRAME_NEXT;
}

void ocd_nl_result_alt_text(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice alt = { r->body, r->body_len };
    ocw_alt_text m = { r->channel_id, r->message_id, r->attachment_id, alt };
    ocw_encode_alt_text(&w, OCW_PROTOCOL_VERSION, &m);
    ocd_nl_fanout_members(ep, conns, r->members, r->n_members, 0, ocd_nl_enc, w.len);
}

void ocd_nl_result_alt_text_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    uint8_t ctx[8];
    for (int i = 0; i < 8; i++) ctx[i] = (uint8_t)(r->attachment_id >> (56 - 8 * i));
    ocw_wbuf w;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice cs = { ctx, sizeof ctx };
    ocw_error e = { r->err_code, 0, cs, ocw_slice_str("description refused") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

int ocd_nl_frame_upload_begin(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_upload_begin ub;
    if (ocw_decode_upload_begin(&p, &ub) != OCW_OK) return -1;
    /* An image's description (60): held to its bound before a byte moves. */
    if (!alt_ok(ub.alt)) {
        if (ocd_nl_send_transfer_error(c, 0, OCW_ERR_MEDIA_INVALID) != 0) return -1;
        return FRAME_NEXT;
    }
    if (c->xfer.state != XFER_NONE) {
        if (ocd_nl_send_transfer_error(c, 0, OCW_ERR_TRANSFER_PROTOCOL) != 0) return -1;
        return FRAME_NEXT;
    }
    if (ub.total_size > ocd_nl_max_attach) {
        if (ocd_nl_send_transfer_error(c, 0, OCW_ERR_ATTACHMENT_TOO_LARGE) != 0) return -1;
        return FRAME_NEXT;
    }
    /* A snippet's text (REQ-226) is held to its own cap here, before a
     * byte of it is sent; ATTACH_MEDIA_SET checks it again when marked. */
    if (ub.media_kind == OCW_MEDIA_SNIPPET && ub.total_size > OCW_SNIPPET_MAX_SIZE) {
        if (ocd_nl_send_transfer_error(c, 0, OCW_ERR_ATTACHMENT_TOO_LARGE) != 0) return -1;
        return FRAME_NEXT;
    }
    /* A demo's files are small and few (demolimits.h). */
    if (ocd_nl_demo_limits && (ub.total_size > OCD_DEMO_MAX_UPLOAD || !ocd_nl_demo_ok(OCD_DL_UPLOAD, c->user_id))) {
        if (ocd_nl_send_transfer_error(c, 0, OCW_ERR_DEMO_LIMIT) != 0) return -1;
        return FRAME_NEXT;
    }
    /* Admission control (REQ-216): refuse at declaration, before a byte
     * moves, rather than failing a half-finished transfer. The reserve
     * below this point belongs to SQLite — spending it on attachments is
     * what would turn "attachments unavailable" into "chat down"
     * (REQ-212). Uses the cached sample, so this costs no syscall. */
    if (ocd_storage_must_refuse(&ocd_nl_sstat, &ocd_nl_spol)) {
        if (ocd_nl_send_transfer_error(c, 0, OCW_ERR_STORAGE_FULL) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_CREATE, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->channel_id = ub.channel_id;
    memcpy(j->idem, ub.idem, OCD_IDEM_LEN);
    j->att_size = ub.total_size;
    j->filename = ub.filename.len ? strndup((const char *)ub.filename.ptr, ub.filename.len) : strdup("");
    j->mime     = ub.mime.len     ? strndup((const char *)ub.mime.ptr, ub.mime.len)         : strdup("");
    j->alt      = ocd_nl_slice_dup(ocw_mime_is_image(ub.mime) ? ub.alt : ocw_slice_str(""));
    if (!j->filename || !j->mime || !j->alt) { return -1; }
    /* What its content check names (DLP.md), kept until the transfer ends. */
    free(c->xfer.up_name); free(c->xfer.up_mime);
    c->xfer.up_channel = ub.channel_id;
    c->xfer.up_name = strdup(j->filename);
    c->xfer.up_mime = strdup(j->mime);
    ocd_nl_xfer_submit(dbw, &c->xfer, j);
    c->xfer.state = XFER_UP_AWAIT_CREATE;
    c->xfer.declared_size = ub.total_size;
    return FRAME_NEXT;
}

int ocd_nl_frame_upload_chunk(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)dbw; (void)frame; (void)flen; (void)hdr;
    ocw_upload_chunk uc;
    if (ocw_decode_upload_chunk(&p, &uc) != OCW_OK) return -1;
    conn_xfer *x = &c->xfer;
    if (x->state != XFER_UP_ACTIVE || uc.attachment_id != x->attachment_id ||
        uc.seq != x->next_seq || uc.data.len > OCW_ATTACH_CHUNK_SIZE ||
        x->received + uc.data.len > x->declared_size) {
        if (ocd_nl_send_transfer_error(c, uc.attachment_id, OCW_ERR_TRANSFER_PROTOCOL) != 0) return -1;
        return FRAME_NEXT;
    }
    /* Hand the bytes to a worker. The job owns a copy because the frame
     * buffer is reused, and because the write may outlive this frame.
     * UPLOAD_ACK is sent on completion, so an ack now means "durably
     * written" rather than merely "received". */
    ocd_xfer_job *wj = ocd_xfer_job_new(OCD_XFER_WRITE, c->conn_id);
    if (!wj) return -1;
    wj->bw = x->bw;
    wj->attachment_id = x->attachment_id;
    wj->len = uc.data.len;
    if (uc.data.len) {
        wj->data = malloc(uc.data.len);
        if (!wj->data) { ocd_xfer_job_free(wj); return -1; }
        memcpy(wj->data, uc.data.ptr, uc.data.len);
    }
    wj->sha = x->sha;   /* the worker hashes what it stores; back with the result */
    x->sha = NULL;
    x->in_flight = 1;
    ocd_xferpool_submit(ocd_nl_xfers, wj);
    /* Stop draining here. Frames already buffered stay buffered, and
     * ocd_nl_update_interest drops EPOLLIN, so no further push can overflow the
     * frame buffer while we are paused (framebuf.h). Draining resumes
     * from the completion handler. */
    return 0;
}

int ocd_nl_frame_upload_end(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)dbw; (void)frame; (void)flen; (void)hdr;
    ocw_upload_end ue;
    if (ocw_decode_upload_end(&p, &ue) != OCW_OK) return -1;
    conn_xfer *x = &c->xfer;
    if (x->state != XFER_UP_ACTIVE || ue.attachment_id != x->attachment_id ||
        x->received != x->declared_size) {
        if (ocd_nl_send_transfer_error(c, ue.attachment_id, OCW_ERR_TRANSFER_PROTOCOL) != 0) return -1;
        return FRAME_NEXT;
    }
    if (!x->sha) {   /* a write failed, and took the digest with it */
        if (ocd_nl_send_transfer_error(c, ue.attachment_id, OCW_ERR_INTERNAL) != 0) return -1;
        return FRAME_NEXT;
    }
    mbedtls_sha256_finish(x->sha, x->digest);
    mbedtls_sha256_free(x->sha); free(x->sha); x->sha = NULL;
    /* Committing can be a full request/response against S3, so it goes
     * to the pool; the ATTACH_FINALIZE job is submitted when it lands.
     * Reaching here means no write is in flight: the read pause above
     * guarantees UPLOAD_END is only dispatched once the previous chunk
     * has completed. */
    ocd_xfer_job *cj = ocd_xfer_job_new(OCD_XFER_COMMIT, c->conn_id);
    if (!cj) return -1;
    cj->bw = x->bw;
    /* COMMIT *consumes* the writer (ocd_blob_put_commit frees it), so
     * ownership moves to the job here. Leaving x->bw set would let a
     * later ocd_nl_xfer_reset abort an already-freed writer — the handle must
     * be reachable from exactly one place at a time. */
    x->bw = NULL;
    cj->attachment_id = x->attachment_id;
    x->state = XFER_UP_AWAIT_COMMIT;
    x->in_flight = 1;
    ocd_xferpool_submit(ocd_nl_xfers, cj);
    return 0;
}

int ocd_nl_frame_download_begin(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_download_begin db;
    if (ocw_decode_download_begin(&p, &db) != OCW_OK) return -1;
    if (c->xfer.state != XFER_NONE) {
        if (ocd_nl_send_transfer_error(c, db.attachment_id, OCW_ERR_TRANSFER_PROTOCOL) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_ATTACH_LOOKUP, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->attachment_id = db.attachment_id;
    ocd_nl_xfer_submit(dbw, &c->xfer, j);
    c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
    c->xfer.attachment_id = db.attachment_id;
    return FRAME_NEXT;
}

/* Noto Sans CJK, for PDFs (ocd_netloop_pdf_font). Set before the loop runs. */
static const uint8_t *g_pdf_font;
static size_t g_pdf_font_len;
void ocd_netloop_pdf_font(const uint8_t *font, size_t len) { g_pdf_font = font; g_pdf_font_len = len; }

static void preview_limits(ocd_preview_limits *l) {
    const ocd_config *cfg = ocd_config_get();
    ocd_preview_limits_default(l);
    l->inline_px = (uint32_t)cfg->previews.inline_px;
    l->expanded_px = (uint32_t)cfg->previews.expanded_px;
    l->max_bytes = cfg->previews.max_bytes;
    l->max_pixels = cfg->previews.max_pixels;
    l->cjk = g_pdf_font;
    l->cjk_len = g_pdf_font_len;
}

/* An image preview (ARCH-137): the download's gate, then the rung. */
int ocd_nl_frame_preview_begin(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_preview_begin pb;
    if (ocw_decode_preview_begin(&p, &pb) != OCW_OK) return -1;
    if (pb.rung != OCD_PREVIEW_RUNG_INLINE && pb.rung != OCD_PREVIEW_RUNG_EXPANDED) {
        if (ocd_nl_send_transfer_error(c, pb.attachment_id, OCW_ERR_PREVIEW_RUNG) != 0) return -1;
        return FRAME_NEXT;
    }
    if (c->xfer.state != XFER_NONE) {
        if (ocd_nl_send_transfer_error(c, pb.attachment_id, OCW_ERR_TRANSFER_PROTOCOL) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_PREVIEW_LOOKUP, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->attachment_id = pb.attachment_id;
    j->pv_rung = pb.rung;
    c->xfer.preview = pb.rung;
    c->xfer.attachment_id = pb.attachment_id;
    ocd_nl_xfer_submit(dbw, &c->xfer, j);
    c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
    return FRAME_NEXT;
}

/* One page of a PDF (REQ-416): the same gate, then a worker draws it. */
int ocd_nl_frame_preview_page(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_preview_page pp;
    if (ocw_decode_preview_page(&p, &pp) != OCW_OK) return -1;
    uint32_t no = c->xfer.state != XFER_NONE ? OCW_ERR_TRANSFER_PROTOCOL : !ocd_config_get()->previews.enabled ? OCW_ERR_PREVIEW_MISSING : 0;
    if (no) {
        if (ocd_nl_send_transfer_error(c, pp.attachment_id, no) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_PREVIEW_LOOKUP, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->attachment_id = pp.attachment_id;
    j->pv_rung = OCW_PREVIEW_RUNG_PAGE_WIRE;
    c->xfer.preview = OCW_PREVIEW_RUNG_PAGE_WIRE;
    c->xfer.pv_page = pp.page;
    c->xfer.attachment_id = pp.attachment_id;
    ocd_nl_xfer_submit(dbw, &c->xfer, j);
    c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
    return FRAME_NEXT;
}

/* The export of a video message (ARCH-135): the download's gate in the
 * lookup, then the copy already made, or the worker makes it. Refused by
 * name, the connection kept, when export is not running here. */
int ocd_nl_frame_export_get(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)frame; (void)flen; (void)hdr;
    ocw_export_get eg;
    if (ocw_decode_export_get(&p, &eg) != OCW_OK) return -1;
    if (!ocd_nl_export) {
        if (export_refuse(c, eg.attachment_id, OCW_ERR_EXPORT_UNAVAILABLE) != 0) return -1;
        return FRAME_NEXT;
    }
    if (c->xfer.state != XFER_NONE) {
        /* One transfer at a time; the one running is left alone. */
        if (export_refuse(c, eg.attachment_id, OCW_ERR_TRANSFER_PROTOCOL) != 0) return -1;
        return FRAME_NEXT;
    }
    ocd_job *j = ocd_job_new(OCD_JOB_EXPORT_LOOKUP, c->conn_id);
    if (!j) return -1;
    j->user_id = c->user_id;
    j->attachment_id = eg.attachment_id;
    j->exp_version = strdup(ocd_nl_export_codecs->version);
    c->xfer.export = 1;
    c->xfer.attachment_id = eg.attachment_id;
    ocd_nl_xfer_submit(dbw, &c->xfer, j);
    c->xfer.state = XFER_DOWN_AWAIT_LOOKUP;
    return FRAME_NEXT;
}

int ocd_nl_frame_transfer_cancel(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, const uint8_t *frame,
                   size_t flen, ocw_header hdr, ocw_rbuf p) {
    (void)ep; (void)conns; (void)dbw; (void)frame; (void)flen; (void)hdr;
    ocw_transfer_cancel tc;
    if (ocw_decode_transfer_cancel(&p, &tc) != OCW_OK) return -1;
    /* A page is asked for once and answered once: given up, it is answered that
     * there is none, unless it was sent whole already and was answered by that. */
    if (c->xfer.state != XFER_NONE && c->xfer.preview == OCW_PREVIEW_RUNG_PAGE_WIRE && c->xfer.attachment_id == tc.attachment_id)
        return ocd_nl_send_transfer_error(c, tc.attachment_id, OCW_ERR_PREVIEW_MISSING) == 0 ? FRAME_NEXT : -1;   /* resets it */
    ocd_nl_xfer_reset(&c->xfer);   /* aborts an open upload blob; drops a download */
    return FRAME_NEXT;
}

void ocd_nl_result_media_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_attach_media_ok mo = { r->attachment_id };
    ocw_encode_attach_media_ok(&w, OCW_PROTOCOL_VERSION, &mo);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_media_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* An ordinary ERROR, not a transfer error: both uploads have finished,
     * and nothing about this refusal touches the connection's transfer. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_slice none = { NULL, 0 };
    ocw_error e = { r->err_code, 0, none, ocw_slice_str("video message refused") };
    ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &e);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_file_list(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    for (size_t i = 0; i < r->n_flist && conns[c->fd]; i++) {
        const ocd_file_row *fr = &r->flist[i];
        ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
        ocw_file_entry fe = { fr->id, fr->channel_id, fr->message_id, fr->uploader_id,
                             fr->size, fr->created_at, fr->reclaimed,
                             ocw_slice_str(fr->filename ? fr->filename : ""),
                             ocw_slice_str(fr->mime ? fr->mime : ""),
                             fr->media_kind, fr->duration_ms };
        ocw_encode_file_entry(&w, OCW_PROTOCOL_VERSION, &fe);
        ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
    }
    if (!conns[c->fd]) return;
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_files term = { r->channel_id, (uint32_t)r->n_flist, r->flist_more };
    ocw_encode_files(&w, OCW_PROTOCOL_VERSION, &term);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_attach_created(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    /* UPLOAD_BEGIN accepted: open the blob sink and tell the client to stream
     * (REQ-140, ARCH-69). The blob bytes never came near the writer thread. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    conn_xfer *x = &c->xfer;
    if (!ocd_nl_xfer_current(x, r) || x->state != XFER_UP_AWAIT_CREATE) return;   /* cancelled, or another's */
    /* Opening an S3 object is a connect + TLS handshake, so it goes to the
     * pool; UPLOAD_READY is sent when it completes. */
    ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_OPEN_W, c->conn_id);
    if (!j || !(j->key = strdup(r->storage_key ? r->storage_key : ""))) {
        ocd_xfer_job_free(j);
        int fd = c->fd;
        ocd_nl_send_transfer_error(c, r->attachment_id, OCW_ERR_INTERNAL);
        if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
        return;
    }
    j->size_hint = r->att_size;
    j->attachment_id = r->attachment_id;
    /* With DLP on, held back from the store until its check allows it. */
    j->held = ocd_nl_dlp_on();
    free(x->up_key);
    x->up_key = strdup(j->key);
    x->attachment_id = r->attachment_id;
    x->declared_size = r->att_size;
    x->received = 0;
    x->next_seq = 0;
    x->state = XFER_UP_AWAIT_OPEN;
    x->in_flight = 1;
    ocd_xferpool_submit(ocd_nl_xfers, j);
    ocd_nl_update_interest(ep, c);
}

void ocd_nl_result_attach_ok(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    /* UPLOAD_END finalized: confirm with the digest computed while streaming. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    conn_xfer *x = &c->xfer;
    if (!ocd_nl_xfer_current(x, r) || x->state != XFER_UP_AWAIT_FINAL) return;
    if (c->wa) {
        /* Through the API: previewed as any upload is, answered over HTTP. */
        uint64_t aid = x->attachment_id;
        preview_submit(aid, r->storage_key, r->mime);
        ocd_nl_xfer_reset(x);
        ocd_nl_webapi_uploaded(ep, conns, dbw, c, aid, r->att_size);
        return;
    }
    int fd = c->fd;
    ocw_upload_ok ok = { x->attachment_id, r->att_size, { x->digest, 32 } };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_upload_ok(&w, OCW_PROTOCOL_VERSION, &ok);
    preview_submit(x->attachment_id, r->storage_key, r->mime);
    ocd_nl_xfer_reset(x);
    ocd_nl_send_bytes(ep, conns, fd, ocd_nl_enc, w.len);
}

void ocd_nl_result_preview_meta(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    /* PREVIEW_BEGIN authorized and the rung there: open it and stream it as
     * a download is, on the preview's own frames. */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    conn_xfer *x = &c->xfer;
    if (!ocd_nl_xfer_current(x, r) || x->state != XFER_DOWN_AWAIT_LOOKUP || !x->preview) return;
    free(x->dl_mime);
    x->dl_mime = strdup(r->pv_mime ? r->pv_mime : "");
    x->pv_w = r->pv_w;
    x->pv_h = r->pv_h;
    const int page = r->pv_rung == OCW_PREVIEW_RUNG_PAGE_WIRE;
    ocd_xfer_job *j = ocd_xfer_job_new(page ? OCD_XFER_PAGE : OCD_XFER_OPEN_R, c->conn_id);
    if (j && page && (j->pv = calloc(1, sizeof *j->pv))) { preview_limits(&j->pv->lim); j->pv->page = x->pv_page; }
    if (!j || !x->dl_mime || (page && !j->pv) || !(j->key = strdup(r->pv_key ? r->pv_key : ""))) {
        ocd_xfer_job_free(j);
        int fd = c->fd;
        ocd_nl_send_transfer_error(c, r->attachment_id, OCW_ERR_INTERNAL);   /* resets the transfer */
        if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
        return;
    }
    j->attachment_id = r->attachment_id;
    x->remaining = r->pv_size;
    x->next_seq = 0;
    x->state = XFER_DOWN_AWAIT_OPEN;
    if (page) {
        x->drawing = j->pv;
        ocd_xferpool_submit(ocd_nl_xfers, j);
        return;
    }
    x->in_flight = 1;
    ocd_xferpool_submit(ocd_nl_xfers, j);
    ocd_nl_update_interest(ep, c);
    /* Served: the last of its kind to be reclaimed. */
    ocd_job *tj = ocd_job_new(OCD_JOB_PREVIEW_TOUCH, 0);
    if (tj) { tj->attachment_id = r->attachment_id; tj->pv_rung = r->pv_rung; ocd_dbwriter_submit(dbw, tj); }
}

void ocd_nl_result_preview_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    conn_xfer *x = &c->xfer;
    if (!ocd_nl_xfer_current(x, r) || x->state != XFER_DOWN_AWAIT_LOOKUP || !x->preview) return;
    int fd = c->fd;
    ocd_nl_send_transfer_error(c, x->attachment_id, r->err_code ? r->err_code : OCW_ERR_INTERNAL);
    if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
}

void ocd_nl_result_export_meta(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    conn_xfer *x = &c->xfer;
    if (!ocd_nl_xfer_current(x, r) || x->state != XFER_DOWN_AWAIT_LOOKUP || !x->export) return;
    if (r->exp_cached) {
        /* Made already: serve it, and mark it used so the storage sweep
         * takes the copies nobody asks for first. */
        ocd_job *tj = ocd_job_new(OCD_JOB_EXPORT_TOUCH, 0);
        if (tj) {
            tj->attachment_id = r->exp_attachment_id;
            tj->exp_version = strdup(ocd_nl_export_codecs->version);
            ocd_dbwriter_submit(dbw, tj);
        }
        export_open_blob(ep, conns, c, r->exp_blob_key, r->exp_bytes, r->exp_duration_ms);
        return;
    }
    const export_fresh *f = export_fresh_find(r->exp_attachment_id);
    if (f) { export_open_blob(ep, conns, c, f->key, f->bytes, f->duration_ms); return; }
    int fd = c->fd;
    export_wait *wt = ocd_nl_export ? calloc(1, sizeof *wt) : NULL;
    int rc = !wt ? -1 : ocd_export_worker_submit(ocd_nl_export, ++ocd_nl_export_req_seq, c->user_id, r->exp_attachment_id,
                                                r->exp_src_key, r->exp_src_size, r->exp_width, r->exp_height);
    if (rc < 0) {
        /* Not running, the person's three are in hand, or the queue is full. */
        free(wt);
        ocd_nl_send_transfer_error(c, r->exp_attachment_id, OCW_ERR_EXPORT_UNAVAILABLE);
        if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
        return;
    }
    wt->req_id = ocd_nl_export_req_seq;
    wt->conn_id = c->conn_id;
    wt->attachment_id = r->exp_attachment_id;
    wt->next = ocd_nl_export_waits;
    ocd_nl_export_waits = wt;
    x->state = XFER_EXPORT_AWAIT_RENDER;
    /* Joining an export that waits for memory: told so now. */
    if (export_queued_at(r->exp_attachment_id) >= 0)
        ocd_nl_send_heavy_queued(ep, conns, c, OCW_HEAVY_KIND_EXPORT, r->exp_attachment_id);
}

void ocd_nl_result_export_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    if (ocd_nl_xfer_current(&c->xfer, r) && c->xfer.state == XFER_DOWN_AWAIT_LOOKUP && c->xfer.export) {
        int fd = c->fd;
        ocd_nl_send_transfer_error(c, r->exp_attachment_id, r->err_code);
        if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
    }
}

void ocd_nl_result_attach_meta(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    /* DOWNLOAD_BEGIN authorized: open the blob and stream it (REQ-141). */
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    conn_xfer *x = &c->xfer;
    if (!ocd_nl_xfer_current(x, r) || x->state != XFER_DOWN_AWAIT_LOOKUP) return;
    /* Stash what DOWNLOAD_INFO needs: this DB result is freed before the
     * blob finishes opening on the worker. */
    free(x->dl_filename); free(x->dl_mime);
    x->dl_filename = strdup(r->filename ? r->filename : "");
    x->dl_mime = strdup(r->mime ? r->mime : "");
    memcpy(x->dl_sha, r->att_sha256, 32);
    x->dl_have_sha = 1;
    ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_OPEN_R, c->conn_id);
    if (!j || !(j->key = strdup(r->storage_key ? r->storage_key : ""))) {
        ocd_xfer_job_free(j);
        int fd = c->fd;
        ocd_nl_send_transfer_error(c, r->attachment_id, OCW_ERR_INTERNAL);
        if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
        return;
    }
    j->attachment_id = r->attachment_id;
    x->attachment_id = r->attachment_id;
    x->remaining = r->att_size;
    x->next_seq = 0;
    x->state = XFER_DOWN_AWAIT_OPEN;
    x->in_flight = 1;
    ocd_xferpool_submit(ocd_nl_xfers, j);
    ocd_nl_update_interest(ep, c);
}

void ocd_nl_result_attach_err(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c || !ocd_nl_xfer_current(&c->xfer, r)) return;   /* a transfer since ended: not this one's error */
    int fd = c->fd;
    ocd_nl_send_transfer_error(c, r->attachment_id, r->err_code);   /* resets the xfer */
    if (conns[fd]) { ocd_nl_flush_out(conns[fd]); ocd_nl_update_interest(ep, conns[fd]); }
}

void ocd_nl_result_file_channels(int ep, conn **conns, ocd_dbwriter *dbw, ocd_dbres *r) {
    (void)dbw;
    ocw_wbuf w;
    conn *c = ocd_nl_find_by_id(conns, r->conn_id);
    if (!c) return;
    ocw_file_channel_entry ents[OCW_MAX_FILE_CHANNELS];
    uint16_t n = 0;
    for (size_t i = 0; i < r->n_fchans && n < OCW_MAX_FILE_CHANNELS; i++) ents[n++] = r->fchans[i];
    ocw_file_channels fc = { n, ents };
    ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
    ocw_encode_file_channels(&w, OCW_PROTOCOL_VERSION, &fc);
    ocd_nl_send_bytes(ep, conns, c->fd, ocd_nl_enc, w.len);
}

/* --- Image previews (ARCH-137) ------------------------------------------------
 * A finished upload that says it is an image is handed to a transfer worker,
 * which reads it, makes its two rungs and stores them (libs/openchimed/src/ocd/preview.c,
 * xferpool.c). The type the uploader gave only decides whether to look: the
 * worker goes by the file's own bytes. Nothing of it reaches the uploader; an
 * image that gets no preview is simply served whole. */
static void preview_submit(uint64_t attachment_id, const char *storage_key, const char *mime) {
    const ocd_config *cfg = ocd_config_get();
    if (!cfg->previews.enabled || !ocd_nl_xfers || !storage_key || !*storage_key || !mime ||
        (strncmp(mime, "image/", 6) != 0 && strcasecmp(mime, "application/pdf") != 0))
        return;
    ocd_xfer_job *j = ocd_xfer_job_new(OCD_XFER_PREVIEW, 0);
    if (!j) return;
    j->attachment_id = attachment_id;
    j->pv = calloc(1, sizeof *j->pv);
    j->key = strdup(storage_key);
    if (!j->pv || !j->key) { ocd_xfer_job_free(j); return; }
    preview_limits(&j->pv->lim);
    /* Each rung under its original's key and its number: an attachment's key is
     * hex alone, so these can name nothing else. */
    for (int i = 0; i < OCD_PREVIEW_RUNGS; i++) {
        size_t n = strlen(storage_key) + 3;
        j->pv->keys[i] = malloc(n);
        if (!j->pv->keys[i]) { ocd_xfer_job_free(j); return; }
        snprintf(j->pv->keys[i], n, "%s-%d", storage_key, i + 1);
    }
    ocd_xferpool_submit(ocd_nl_xfers, j);
}

/* A preview job back from its worker: the rows for what it made, and the
 * original's dimensions whatever it made. */
static void preview_done(ocd_dbwriter *dbw, ocd_xfer_job *j) {
    ocd_xfer_preview *pv = j->pv;
    if (!pv) return;
    if (pv->status != OCD_PREVIEW_MADE && pv->status != OCD_PREVIEW_SMALL && pv->status != OCD_PREVIEW_PASSTHROUGH)
        fprintf(stderr, "openchimed: attachment %llu: no preview (%s)\n", (unsigned long long)j->attachment_id,
                ocd_preview_status_name(pv->status));
    if (!pv->stored && !(pv->width && pv->height)) return;
    ocd_job *sj = ocd_job_new(OCD_JOB_PREVIEW_STORE, 0);
    if (!sj) return;
    sj->attachment_id = j->attachment_id;
    sj->pv_width = pv->width;
    sj->pv_height = pv->height;
    if (pv->stored) {
        sj->pv_count = OCD_PREVIEW_RUNGS;
        for (int i = 0; i < OCD_PREVIEW_RUNGS; i++) {
            sj->pv_keys[i] = pv->keys[i];          /* moved */
            pv->keys[i] = NULL;
            sj->pv_mime[i] = strdup(pv->rung_mime[i] ? pv->rung_mime[i] : "");
            sj->pv_w[i] = pv->rung_w[i];
            sj->pv_h[i] = pv->rung_h[i];
            sj->pv_size[i] = pv->rung_size[i];
        }
    }
    ocd_dbwriter_submit(dbw, sj);
}

/* A connection's blob job is over, whichever it was: the frames that came while
 * it ran are taken up, its answer sent, and it is read again. Without this a
 * frame sent as an upload opens or ends would wait for the next one to come. */
static void xfer_resume(int ep, conn **conns, conn *c, ocd_dbwriter *dbw) {
    int fd = c->fd;
    if (!c->xfer.in_flight) {
        if (ocd_nl_drain_frames(ep, conns, c, dbw) < 0) { ocd_nl_flush_out(c); ocd_nl_conn_close(ep, conns, fd); return; }
        if (!conns[fd]) return;
    }
    if (ocd_nl_flush_out(c) < 0) { ocd_nl_conn_close(ep, conns, fd); return; }
    ocd_nl_update_interest(ep, c);
}

/* Collect one finished blob job (ARCH-69) and advance that transfer.
 *
 * The connection may have closed while the job was with a worker, which is the
 * case this whole design exists to make safe: the handle travels with the job,
 * so if the connection is gone we still own something valid and release it here
 * rather than leaking it. Nothing dereferences a stale `conn *` — the job
 * carries a conn_id and connection ids are never reused. */
void ocd_nl_deliver_xfer_result(int ep, conn **conns, ocd_dbwriter *dbw, ocd_xfer_job *j) {
    if (j->op == OCD_XFER_PREVIEW) { preview_done(dbw, j); return; }
    if (j->op == OCD_XFER_PUT) { ocd_nl_app_icon_stored(dbw, j); return; }
    conn *c = ocd_nl_find_by_id(conns, j->conn_id);
    if (!c) {
        /* Orphaned: release whatever the job is still holding, off-thread. */
        if (j->bw) {
            ocd_xfer_job *ab = ocd_xfer_job_new(OCD_XFER_ABORT, 0);
            if (ab) { ab->bw = j->bw; ocd_xferpool_submit(ocd_nl_xfers, ab); }
        }
        if (j->br) {
            ocd_xfer_job *cl = ocd_xfer_job_new(OCD_XFER_CLOSE, 0);
            if (cl) { cl->br = j->br; ocd_xferpool_submit(ocd_nl_xfers, cl); }
        }
        return;
    }

    conn_xfer *x = &c->xfer;
    int fd = c->fd;
    ocw_wbuf w;

    /* A page drawn for a transfer that has ended: the one now in progress, if
     * any, has nothing to do with it. */
    if (j->op == OCD_XFER_PAGE) {
        if (x->drawing != j->pv) {
            ocd_xfer_job *cl = j->br ? ocd_xfer_job_new(OCD_XFER_CLOSE, 0) : NULL;
            if (cl) { cl->br = j->br; ocd_xferpool_submit(ocd_nl_xfers, cl); }
            return;
        }
        x->drawing = NULL;
    }

    /* The job is done, so the connection owns its transfer state again. Clear
     * this before anything below, since ocd_nl_xfer_reset consults it to decide
     * whether a handle is ours to release. */
    x->in_flight = 0;

    /* A stale completion for a transfer the client already abandoned (it sent
     * TRANSFER_CANCEL, or started a new one). Release the handle and stop. */
    if (j->attachment_id && x->attachment_id != j->attachment_id) {
        if (j->bw) {
            ocd_xfer_job *ab = ocd_xfer_job_new(OCD_XFER_ABORT, 0);
            if (ab) { ab->bw = j->bw; ocd_xferpool_submit(ocd_nl_xfers, ab); }
        }
        if (j->br) {
            ocd_xfer_job *cl = ocd_xfer_job_new(OCD_XFER_CLOSE, 0);
            if (cl) { cl->br = j->br; ocd_xferpool_submit(ocd_nl_xfers, cl); }
        }
        xfer_resume(ep, conns, c, dbw);
        return;
    }

    if (c->wa && ocd_nl_webapi_xfer(ep, conns, dbw, c, j)) return;   /* a file over HTTP */

    switch (j->op) {
    case OCD_XFER_OPEN_W:
        if (j->rc != 0 || !j->bw || x->state != XFER_UP_AWAIT_OPEN) {
            if (j->bw) {   /* opened, but the client moved on */
                ocd_xfer_job *ab = ocd_xfer_job_new(OCD_XFER_ABORT, 0);
                if (ab) { ab->bw = j->bw; ocd_xferpool_submit(ocd_nl_xfers, ab); }
            }
            ocd_nl_send_transfer_error(c, j->attachment_id, OCW_ERR_INTERNAL);
            break;
        }
        x->bw = j->bw;
        if (!(x->sha = malloc(sizeof *x->sha))) {
            ocd_nl_xfer_reset(x);   /* aborts the writer: no job is out */
            ocd_nl_send_transfer_error(c, j->attachment_id, OCW_ERR_INTERNAL);
            break;
        }
        mbedtls_sha256_init(x->sha);
        mbedtls_sha256_starts(x->sha, 0);
        x->state = XFER_UP_ACTIVE;
        {
            ocw_upload_ready rd = { x->attachment_id, OCW_ATTACH_CHUNK_SIZE, UPLOAD_WINDOW };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_encode_upload_ready(&w, OCW_PROTOCOL_VERSION, &rd);
            if (ocd_nl_out_append(c, ocd_nl_enc, w.len) != 0) { ocd_nl_conn_close(ep, conns, fd); return; }
        }
        break;

    case OCD_XFER_WRITE:
        if (j->rc != 0 || x->state != XFER_UP_ACTIVE) {
            ocd_nl_send_transfer_error(c, j->attachment_id, OCW_ERR_INTERNAL);
            break;
        }
        /* The worker hashed what it stored; the digest comes back here. */
        x->sha = j->sha;
        j->sha = NULL;
        x->received += j->len;
        x->next_seq++;
        {
            ocw_upload_ack ack = { x->attachment_id, x->next_seq };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_encode_upload_ack(&w, OCW_PROTOCOL_VERSION, &ack);
            if (ocd_nl_out_append(c, ocd_nl_enc, w.len) != 0) { ocd_nl_conn_close(ep, conns, fd); return; }
        }
        break;

    case OCD_XFER_COMMIT:
        if (j->rc != 0 || x->state != XFER_UP_AWAIT_COMMIT) {
            ocd_nl_send_transfer_error(c, j->attachment_id, OCW_ERR_INTERNAL);
            break;
        }
        {
            ocd_job *fj = ocd_job_new(OCD_JOB_ATTACH_FINALIZE, c->conn_id);
            if (!fj) { ocd_nl_send_transfer_error(c, j->attachment_id, OCW_ERR_INTERNAL); break; }
            fj->user_id = c->user_id;
            fj->attachment_id = x->attachment_id;
            fj->att_size = x->received;
            memcpy(fj->att_sha256, x->digest, 32);
            x->state = XFER_UP_AWAIT_FINAL;
            /* Its content checked first, when DLP is on (DLP.md). */
            if (!ocd_nl_dlp_upload(ep, conns, dbw, c, fj)) ocd_nl_xfer_submit(dbw, x, fj);
        }
        break;

    case OCD_XFER_PAGE:
    case OCD_XFER_OPEN_R:
        if (j->rc != 0 || !j->br || x->state != XFER_DOWN_AWAIT_OPEN) {
            if (j->br) {
                ocd_xfer_job *cl = ocd_xfer_job_new(OCD_XFER_CLOSE, 0);
                if (cl) { cl->br = j->br; ocd_xferpool_submit(ocd_nl_xfers, cl); }
            }
            /* A preview's bytes gone from under its row: the client is told the
             * preview is missing, and fetches the original. */
            ocd_nl_send_transfer_error(c, j->attachment_id,
                                j->rc == OCD_XFER_GONE ? (x->preview ? OCW_ERR_PREVIEW_MISSING : OCW_ERR_ATTACHMENT_GONE)
                                                      : OCW_ERR_INTERNAL);
            break;
        }
        x->br = j->br;
        x->state = XFER_DOWN_ACTIVE;
        if (j->op == OCD_XFER_PAGE) {
            x->remaining = j->blob_size;
            ocw_preview_page_info pi = { x->attachment_id, x->pv_page, j->pv->pages, j->pv->rung_w[0], j->pv->rung_h[0],
                                        ocw_slice_str(j->pv->rung_mime[0]), x->remaining };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_encode_preview_page_info(&w, OCW_PROTOCOL_VERSION, &pi);
            if (ocd_nl_out_append(c, ocd_nl_enc, w.len) != 0) { ocd_nl_conn_close(ep, conns, fd); return; }
            ocd_nl_download_pump(c);
            break;
        }
        if (x->preview) {
            ocw_preview_info pi = { x->attachment_id, x->preview, x->pv_w, x->pv_h,
                                   ocw_slice_str(x->dl_mime ? x->dl_mime : ""), x->remaining };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_encode_preview_info(&w, OCW_PROTOCOL_VERSION, &pi);
            if (ocd_nl_out_append(c, ocd_nl_enc, w.len) != 0) { ocd_nl_conn_close(ep, conns, fd); return; }
            ocd_nl_download_pump(c);
            break;
        }
        if (x->export) {
            ocw_export_info ei = { x->attachment_id, x->export_duration_ms, x->remaining };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_encode_export_info(&w, OCW_PROTOCOL_VERSION, &ei);
            if (ocd_nl_out_append(c, ocd_nl_enc, w.len) != 0) { ocd_nl_conn_close(ep, conns, fd); return; }
            ocd_nl_download_pump(c);
            break;
        }
        if (x->audio) {
            ocw_audio_info ai = { x->audio_message_id, x->audio_duration_ms, x->remaining };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_encode_audio_info(&w, OCW_PROTOCOL_VERSION, &ai);
            if (ocd_nl_out_append(c, ocd_nl_enc, w.len) != 0) { ocd_nl_conn_close(ep, conns, fd); return; }
            ocd_nl_download_pump(c);
            break;
        }
        {
            ocw_download_info di = { x->attachment_id,
                                    ocw_slice_str(x->dl_filename ? x->dl_filename : ""),
                                    ocw_slice_str(x->dl_mime ? x->dl_mime : ""),
                                    x->remaining, { x->dl_sha, 32 } };
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            ocw_encode_download_info(&w, OCW_PROTOCOL_VERSION, &di);
            if (ocd_nl_out_append(c, ocd_nl_enc, w.len) != 0) { ocd_nl_conn_close(ep, conns, fd); return; }
        }
        ocd_nl_download_pump(c);
        break;

    case OCD_XFER_READ:
        if (j->rc != 0 || j->len == 0 || x->state != XFER_DOWN_ACTIVE) {
            ocd_nl_send_transfer_error(c, j->attachment_id, OCW_ERR_INTERNAL);
            break;
        }
        {
            ocw_wbuf_init(&w, ocd_nl_enc, OCW_MAX_FRAME_SIZE);
            if (x->audio) {
                ocw_audio_chunk ac = { x->audio_message_id, x->next_seq, { j->data, j->len } };
                ocw_encode_audio_chunk(&w, OCW_PROTOCOL_VERSION, &ac);
            } else if (x->export) {
                ocw_export_chunk ec = { x->attachment_id, x->next_seq, { j->data, j->len } };
                ocw_encode_export_chunk(&w, OCW_PROTOCOL_VERSION, &ec);
            } else if (x->preview) {
                ocw_preview_chunk pc = { x->attachment_id, x->preview, x->next_seq, { j->data, j->len } };
                ocw_encode_preview_chunk(&w, OCW_PROTOCOL_VERSION, &pc);
            } else {
                ocw_download_chunk ch = { x->attachment_id, x->next_seq, { j->data, j->len } };
                ocw_encode_download_chunk(&w, OCW_PROTOCOL_VERSION, &ch);
            }
            if (ocd_nl_out_append(c, ocd_nl_enc, w.len) != 0) { ocd_nl_conn_close(ep, conns, fd); return; }
        }
        x->next_seq++;
        x->remaining -= (uint64_t)j->len;
        ocd_nl_download_pump(c);                      /* ask for the next slice */
        break;

    case OCD_XFER_ABORT:
    case OCD_XFER_CLOSE:
    case OCD_XFER_DELETE:
    case OCD_XFER_RELEASE:
    case OCD_XFER_PREVIEW:                       /* belongs to no connection */
    case OCD_XFER_PUT:
        break;                                  /* submitted fire-and-forget */
    }

    if (!conns[fd]) return;                     /* closed above */
    xfer_resume(ep, conns, c, dbw);
}
