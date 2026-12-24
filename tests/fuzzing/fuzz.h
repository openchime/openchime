/* The nightly suite's fuzzing harnesses (docs/details/TESTING.md §2.2b). Each
 * harness is a function over one input, called by libFuzzer, through which each
 * night also every checked-in corpus file and reproducer is replayed
 * (tools/nightly/fuzz.sh). A harness aborts on a broken contract, so the
 * fuzzer and the sanitizers report it the same way as a crash. */

#ifndef OC_FUZZ_H
#define OC_FUZZ_H

#include <stddef.h>
#include <stdint.h>

#include "ocw/protocol.h"

#include <stdio.h>
#include <stdlib.h>

/* Called with the decoder's name when it returns neither OCW_OK nor
 * OCW_E_MALFORMED. */
typedef void (*oc_fuzz_bad_fn)(const char *what);

/* Every payload decoder over `buf`, each on its own reader. None may crash or
 * read past `len`. */
static inline void oc_fuzz_decode_all(const uint8_t *buf, size_t len, oc_fuzz_bad_fn bad);

/* The harnesses: 0, or abort(). */
int oc_fuzz_frame(const uint8_t *data, size_t len);
int oc_fuzz_framebuf(const uint8_t *data, size_t len);
/* The pre-authentication parsers (docs/details/TESTING.md, "Fuzzing"). */
int oc_fuzz_http(const uint8_t *data, size_t len);
int oc_fuzz_ws(const uint8_t *data, size_t len);
int oc_fuzz_proxy(const uint8_t *data, size_t len);
int oc_fuzz_json(const uint8_t *data, size_t len);
/* The HTTP API's request reader (docs/details/API.md), before any token is checked. */
int oc_fuzz_webapi(const uint8_t *data, size_t len);
/* A channel's RSS and Atom feeds, fetched from anywhere on the web (REQ-403). */
int oc_fuzz_feed(const uint8_t *data, size_t len);
int oc_fuzz_cbor(const uint8_t *data, size_t len);
int oc_fuzz_jwt(const uint8_t *data, size_t len);
int oc_fuzz_webauthn(const uint8_t *data, size_t len);
int oc_fuzz_idtoken(const uint8_t *data, size_t len);
/* The image-preview decoders (ARCH-137). */
int oc_fuzz_image(const uint8_t *data, size_t len);
/* The session state machine: the loop's dispatch and the writer (session.c). */
int oc_fuzz_session(const uint8_t *data, size_t len);
/* Apps (docs/details/APPS.md): a manifest, Block Kit, an uploaded package. */
int oc_fuzz_manifest(const uint8_t *data, size_t len);
int oc_fuzz_blocks(const uint8_t *data, size_t len);
int oc_fuzz_apppkg(const uint8_t *data, size_t len);

/* A frame the daemon wrote, read by the client's decoder for its type: that
 * decoder's ocw_result, or OC_FUZZ_NOT_SENT for a type the daemon never sends. */
#define OC_FUZZ_NOT_SENT 1
static inline int oc_fuzz_decode_server(uint16_t type, const uint8_t *buf, size_t len);

/* The end-to-end encryption code: a private DM's handshake and ratchet, a
 * call's SFrame packets and sealed media keys. */
int oc_fuzz_noise(const uint8_t *data, size_t len);
int oc_fuzz_ratchet(const uint8_t *data, size_t len);
int oc_fuzz_sframe(const uint8_t *data, size_t len);
int oc_fuzz_hpke(const uint8_t *data, size_t len);

/* An input as `n` parts, for a function that takes several: each part but the
 * last is prefixed by its length, a big-endian u16, cut short where the input
 * ends; the last is the rest. Each part is copied and NUL-terminated (into
 * `buf`, which must hold len + n bytes), since several take strings. */
static inline void oc_fuzz_split(const uint8_t *data, size_t len, size_t n,
                                 char *buf, const char **part, size_t *plen) {
    size_t at = 0, out = 0;
    for (size_t i = 0; i < n; i++) {
        size_t want;
        if (i + 1 < n) {
            want = at + 2 <= len ? ((size_t)data[at] << 8 | data[at + 1]) : 0;
            at = at + 2 <= len ? at + 2 : len;
        } else {
            want = len - at;
        }
        if (want > len - at) want = len - at;
        part[i] = buf + out;
        plen[i] = want;
        for (size_t k = 0; k < want; k++) buf[out + k] = (char)data[at + k];
        buf[out + want] = '\0';
        out += want + 1;
        at += want;
    }
}

/* Stop, saying which harness and why: what every contract check does. */
#define OC_FUZZ_BROKEN(harness, why) do { \
        fprintf(stderr, "fuzz %s: %s\n", (harness), (why)); abort(); } while (0)


/* ---- the implementation, inlined: a test folder holds no helper .c ---- */
#include <string.h>
/* Every payload decoder, each over its own reader (tests/fuzzing/fuzz.h). Shared
 * by the libFuzzer harnesses under tests/fuzzing/, so a new message type is added
 * here once. */



static inline void oc_fuzz_decode_all(const uint8_t *buf, size_t len, oc_fuzz_bad_fn bad) {
    ocw_rbuf p;
    ocw_result rc;
    (void)rc;

    #define D(call) do { ocw_rbuf_init(&p, buf, len); rc = (call); \
        if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad(#call); } while (0)

    ocw_hello hello; D(ocw_decode_hello(&p, &hello));
    ocw_welcome wel; D(ocw_decode_welcome(&p, &wel));
    ocw_reject rej; D(ocw_decode_reject(&p, &rej));
    ocw_auth_challenge ac; D(ocw_decode_auth_challenge(&p, &ac));
    ocw_auth au; D(ocw_decode_auth(&p, &au));
    ocw_auth_ok aok; D(ocw_decode_auth_ok(&p, &aok));
    ocw_logout lo; D(ocw_decode_logout(&p, &lo));
    ocw_send s = {0}; D(ocw_decode_send(&p, &s));
    ocw_send_ack sa; D(ocw_decode_send_ack(&p, &sa));
    ocw_broadcast b; D(ocw_decode_broadcast(&p, &b));
    ocw_client_ack ca; D(ocw_decode_client_ack(&p, &ca));
    ocw_edit ed; D(ocw_decode_edit(&p, &ed));
    ocw_delete de; D(ocw_decode_delete(&p, &de));
    ocw_msg_edited me; D(ocw_decode_msg_edited(&p, &me));
    ocw_msg_deleted md; D(ocw_decode_msg_deleted(&p, &md));
    ocw_react rc2; D(ocw_decode_react(&p, &rc2));
    ocw_reaction_updated ru; D(ocw_decode_reaction_updated(&p, &ru));
    ocw_list_reactions lr; D(ocw_decode_list_reactions(&p, &lr));
    ocw_send_reply sr = {0}; D(ocw_decode_send_reply(&p, &sr));
    ocw_thread_reply tr = {0}; D(ocw_decode_thread_reply(&p, &tr));
    ocw_list_thread lt; D(ocw_decode_list_thread(&p, &lt));
    ocw_thread th; D(ocw_decode_thread(&p, &th));
    ocw_thread_meta tm; D(ocw_decode_thread_meta(&p, &tm));
    ocw_create_channel cc; D(ocw_decode_create_channel(&p, &cc));
    ocw_channel_info ci; D(ocw_decode_channel_info(&p, &ci));
    ocw_channel_ref cr; D(ocw_decode_join_channel(&p, &cr));
    ocw_channel_member_op cm; D(ocw_decode_invite_to_channel(&p, &cm));
    ocw_set_role srr; D(ocw_decode_set_role(&p, &srr));
    ocw_invite_user iu; D(ocw_decode_invite_user(&p, &iu));
    ocw_remove_user rmu; D(ocw_decode_remove_user(&p, &rmu));
    ocw_user_updated uu; D(ocw_decode_user_updated(&p, &uu));
    ocw_invite_created ic; D(ocw_decode_invite_created(&p, &ic));
    ocw_backfill_done bd; D(ocw_decode_backfill_done(&p, &bd));
    ocw_error er; D(ocw_decode_error(&p, &er));
    ocw_open_dm odm; D(ocw_decode_open_dm(&p, &odm));
    ocw_set_presence sp; D(ocw_decode_set_presence(&p, &sp));
    ocw_presence_update pu; D(ocw_decode_presence_update(&p, &pu));
    ocw_typing ty; D(ocw_decode_typing(&p, &ty));
    ocw_typing_update tu2; D(ocw_decode_typing_update(&p, &tu2));
    ocw_set_notify_pref snp; D(ocw_decode_set_notify_pref(&p, &snp));
    D(ocw_decode_list_notify_prefs(&p));
    { ocw_notify_pref_entry ne[4]; uint16_t nc = 0;
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_notify_prefs(&p, ne, 4, &nc, NULL);
      if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_notify_prefs"); }
    { ocw_schedule sc; ocw_schedule_day days[OCW_SCHEDULE_DAYS];
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_schedule(&p, &sc, days); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_schedule"); }
    { ocw_slice terms[8]; uint8_t nt = 0; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_set_keywords(&p, terms, 8, &nt); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_set_keywords"); }
    { ocw_post_poll pp; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_post_poll(&p, &pp); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_post_poll"); }
    { ocw_vote vo; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_vote(&p, &vo); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_vote"); }
    { ocw_poll_msg po; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_poll(&p, &po); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_poll"); }
    { ocw_edit_poll ep; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_edit_poll(&p, &ep); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_edit_poll"); }
    { ocw_get_profile gp; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_get_profile(&p, &gp); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_get_profile"); }
    { ocw_set_collapsed sc; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_set_collapsed(&p, &sc); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_set_collapsed"); }
    { ocw_list_poll_voters lv; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_list_poll_voters(&p, &lv); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_list_poll_voters"); }
    { ocw_poll_voter pv[4]; uint16_t npv = 0; uint64_t pmid = 0; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_poll_voters(&p, pv, 4, &npv, &pmid); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_poll_voters"); }
    { uint64_t pe[8]; uint8_t np = 0; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_set_priority(&p, pe, 8, &np); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_set_priority"); }
    { ocw_slice terms[8]; uint8_t nt = 0; uint64_t pe[8]; uint8_t np = 0;
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_alert_prefs(&p, terms, 8, &nt, pe, 8, &np);
      if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_alert_prefs"); }
    { ocw_snooze sn; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_snooze(&p, &sn); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_snooze"); }
    ocw_call_join cj; D(ocw_decode_call_join(&p, &cj));
    { ocw_call_start cst; uint64_t inv[4]; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_call_start(&p, &cst, inv, 4); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_call_start"); }
    ocw_call_subject csu; D(ocw_decode_call_subject(&p, &csu));
    ocw_call_history chi; D(ocw_decode_call_history(&p, &chi));
    { ocw_call_history_page chp; ocw_call_hist_entry che[4]; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_call_history_page(&p, &chp, che, 4); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_call_history_page"); }
    ocw_call_detail cdt; D(ocw_decode_call_detail(&p, &cdt));
    { static ocw_call_stay a1[OCW_CALL_PAGE_STAYS]; static ocw_call_invitee a2[OCW_CALL_PAGE_INVITEES];
      static ocw_call_event a3[OCW_CALL_PAGE_EVENTS]; static ocw_call_recording a4[OCW_CALL_PAGE_RECORDINGS];
      static ocw_call_tline a5[OCW_CALL_PAGE_LINES]; ocw_call_page cpg; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_call_page(&p, &cpg, a1, a2, a3, a4, a5); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_call_page"); }
    ocw_call_delete cdl; D(ocw_decode_call_delete(&p, &cdl));
    ocw_call_record crc; D(ocw_decode_call_record(&p, &crc));
    ocw_call_leave cle; D(ocw_decode_call_leave(&p, &cle));
    { ocw_call_joined jn; ocw_call_part pr[4]; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_call_joined(&p, &jn, pr, 4); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_call_joined"); }
    { ocw_call_roster ros; ocw_call_part pr[4]; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_call_roster(&p, &ros, pr, 4); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_call_roster"); }
    { ocw_call_invite ci; uint64_t us[4]; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_call_invite(&p, &ci, us, 4); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_call_invite"); }
    ocw_call_decline cdc; D(ocw_decode_call_decline(&p, &cdc));
    ocw_call_end cen; D(ocw_decode_call_end(&p, &cen));
    { ocw_call_state cs; uint64_t pp[4], ii[4]; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_call_state(&p, &cs, pp, 4, ii, 4); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_call_state"); }
    { ocw_call_key ck; ocw_call_key_entry ke[4]; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_call_key(&p, &ck, ke, 4); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_call_key"); }
    ocw_call_key_for ckf; D(ocw_decode_call_key_for(&p, &ckf));
    ocw_pdm_open po; D(ocw_decode_pdm_open(&p, &po));
    ocw_pdm_opened pod; D(ocw_decode_pdm_opened(&p, &pod));
    ocw_pdm_invite pin; D(ocw_decode_pdm_invite(&p, &pin));
    ocw_pdm_hs phs; D(ocw_decode_pdm_hs(&p, &phs));
    ocw_pdm_msg pmsg; D(ocw_decode_pdm_msg(&p, &pmsg));
    ocw_pdm_end pend; D(ocw_decode_pdm_end(&p, &pend));
    ocw_call_share csh; D(ocw_decode_call_share(&p, &csh));
    ocw_call_media_pkt cmu; D(ocw_decode_call_media_up(&p, &cmu));
    ocw_call_media_pkt cmd; D(ocw_decode_call_media_down(&p, &cmd));
    ocw_call_camera ccam; D(ocw_decode_call_camera(&p, &ccam));
    { ocw_call_video_sub cvs; uint64_t vu[4]; ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_call_video_sub(&p, &cvs, vu, 4); if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_call_video_sub"); }
    ocw_list_files lfz; D(ocw_decode_list_files(&p, &lfz));
    ocw_file_entry fez; D(ocw_decode_file_entry(&p, &fez));
    ocw_files fsz;      D(ocw_decode_files(&p, &fsz));
    ocw_upload_begin ub; D(ocw_decode_upload_begin(&p, &ub));
    ocw_upload_ready urd; D(ocw_decode_upload_ready(&p, &urd));
    ocw_upload_chunk uc; D(ocw_decode_upload_chunk(&p, &uc));
    ocw_upload_ack uak; D(ocw_decode_upload_ack(&p, &uak));
    ocw_upload_end ue2; D(ocw_decode_upload_end(&p, &ue2));
    ocw_upload_ok uok; D(ocw_decode_upload_ok(&p, &uok));
    ocw_download_begin db; D(ocw_decode_download_begin(&p, &db));
    ocw_download_info di; D(ocw_decode_download_info(&p, &di));
    ocw_download_chunk dc; D(ocw_decode_download_chunk(&p, &dc));
    ocw_download_end den; D(ocw_decode_download_end(&p, &den));
    ocw_preview_begin pvb; D(ocw_decode_preview_begin(&p, &pvb));
    ocw_preview_info pvi; D(ocw_decode_preview_info(&p, &pvi));
    ocw_preview_chunk pvc; D(ocw_decode_preview_chunk(&p, &pvc));
    ocw_preview_end pve; D(ocw_decode_preview_end(&p, &pve));
    ocw_create_agent cag; D(ocw_decode_create_agent(&p, &cag));
    ocw_agent_token agt; D(ocw_decode_agent_token(&p, &agt));
    ocw_remove_agent rag; D(ocw_decode_remove_agent(&p, &rag));
    ocw_mint_agent_token mat; D(ocw_decode_mint_agent_token(&p, &mat));
    ocw_list_agent_tokens lat; D(ocw_decode_list_agent_tokens(&p, &lat));
    ocw_revoke_agent_token rat; D(ocw_decode_revoke_agent_token(&p, &rat));
    ocw_create_outgoing_webhook cow; D(ocw_decode_create_outgoing_webhook(&p, &cow));
    ocw_outgoing_webhook_secret ows; D(ocw_decode_outgoing_webhook_secret(&p, &ows));
    ocw_release_notes_get rng; D(ocw_decode_release_notes_get(&p, &rng));
    ocw_release_notes rnn; D(ocw_decode_release_notes(&p, &rnn));
    ocw_set_outgoing_webhook sow; D(ocw_decode_set_outgoing_webhook(&p, &sow));
    ocw_delete_outgoing_webhook dow; D(ocw_decode_delete_outgoing_webhook(&p, &dow));
    { ocw_outgoing_webhook_entry we2[2]; uint16_t nc = 0;
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_outgoing_webhook_list(&p, we2, 2, &nc);
      if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_outgoing_webhook_list"); }
    { ocw_agent_token_entry te[4]; uint16_t nc = 0; uint64_t aid = 0;
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_agent_token_list(&p, &aid, te, 4, &nc);
      if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_agent_token_list"); }
    ocw_connection_code ccd; D(ocw_decode_connection_code(&p, &ccd));
    ocw_connection_request crq; D(ocw_decode_connection_request(&p, &crq));
    ocw_connection_decide cnd; D(ocw_decode_connection_decide(&p, &cnd));
    ocw_connection_decided cnx; D(ocw_decode_connection_decided(&p, &cnx));
    ocw_list_connections lcn; D(ocw_decode_list_connections(&p, &lcn));
    ocw_revoke_connection rcn; D(ocw_decode_revoke_connection(&p, &rcn));
    { ocw_connection_entry ce[4]; uint16_t nc = 0; uint8_t all = 0;
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_connection_list(&p, &all, ce, 4, &nc);
      if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_connection_list"); }
    ocw_transfer_cancel tc; D(ocw_decode_transfer_cancel(&p, &tc));
    ocw_create_webhook cwh; D(ocw_decode_create_webhook(&p, &cwh));
    D(ocw_decode_list_groups(&p));
    ocw_create_group cgr; D(ocw_decode_create_group(&p, &cgr));
    ocw_update_group ugr; D(ocw_decode_update_group(&p, &ugr));
    ocw_group_ref grf; D(ocw_decode_group_ref(&p, &grf));
    static ocw_group_members_op gmo; D(ocw_decode_group_members_op(&p, &gmo));
    static uint64_t gmem[OCW_MAX_GROUP_MEMBERS]; ocw_group_info gin;
    D(ocw_decode_group_info(&p, &gin, gmem, OCW_MAX_GROUP_MEMBERS));
    ocw_groups_end gend; D(ocw_decode_groups_end(&p, &gend));
    ocw_channel_group_op cgo; D(ocw_decode_channel_group_op(&p, &cgo));
    uint64_t vids[OCW_MAX_MEMBER_LIST]; ocw_channel_via_group cvg;
    D(ocw_decode_channel_via_group(&p, &cvg, vids, OCW_MAX_MEMBER_LIST));
    ocw_mention_unresolved_more umo; D(ocw_decode_mention_unresolved_more(&p, &umo));
    uint64_t cgids[OCW_MAX_CHANNEL_GROUPS]; ocw_channel_groups cgs;
    D(ocw_decode_channel_groups(&p, &cgs, cgids, OCW_MAX_CHANNEL_GROUPS));
    ocw_webhook_info whi; D(ocw_decode_webhook_info(&p, &whi));
    ocw_list_webhooks lwh; D(ocw_decode_list_webhooks(&p, &lwh));
    ocw_delete_webhook dwh; D(ocw_decode_delete_webhook(&p, &dwh));
    ocw_webhook_deleted wdh; D(ocw_decode_webhook_deleted(&p, &wdh));
    { ocw_webhook_list_entry we[4]; uint16_t nc = 0;
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_webhook_list(&p, we, 4, &nc);
      if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_webhook_list"); }

    /* Array/paging decoders with small caller buffers. */
    { ocw_cursor cur[4]; uint16_t nc = 0;
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_backfill_request(&p, cur, 4, &nc);
      if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_backfill_request"); }
    { ocw_channel_list_entry ce[4]; uint16_t nc = 0;
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_channel_list(&p, ce, 4, &nc);
      if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_channel_list"); }
    { ocw_user_list_entry ue[4]; uint16_t nc = 0;
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_user_list(&p, ue, 4, &nc);
      if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_user_list"); }
    { ocw_reaction_entry re[4]; uint16_t nc = 0; uint64_t mid = 0;
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_reactions(&p, re, 4, &nc, &mid);
      if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_reactions"); }
    { ocw_search_result_entry se[4]; uint16_t nc = 0; uint8_t tr2 = 0;
      ocw_rbuf_init(&p, buf, len);
      rc = ocw_decode_search_results(&p, se, 4, &nc, &tr2);
      if (rc != OCW_OK && rc != OCW_E_MALFORMED) bad("ocw_decode_search_results"); }

    #undef D
}

/* One frame's payload as the client reads it: the decoder for `type`, among the
 * frames the daemon sends (PROTOCOL.md, those marked S->C or both ways). Its
 * result, or OC_FUZZ_NOT_SENT for a type the daemon never sends. The
 * session harness holds every frame the daemon writes to this. The lists'
 * room is past anything the daemon sends in one frame, so a refusal is the
 * frame's and not the room's. */
#define OC_FUZZ_ROOM 2048u
#define R(arr) static arr[OC_FUZZ_ROOM]
static inline int oc_fuzz_decode_server(uint16_t type, const uint8_t *buf, size_t len) {
    ocw_rbuf p;
    ocw_rbuf_init(&p, buf, len);
    uint16_t n16 = 0; uint8_t n8 = 0, b8 = 0, b8b = 0; uint64_t id = 0;
    switch (type) {
    case OCW_MSG_WELCOME: { ocw_welcome m; memset(&m, 0, sizeof m); return ocw_decode_welcome(&p, &m); }
    case OCW_MSG_REJECT: { ocw_reject m; memset(&m, 0, sizeof m); return ocw_decode_reject(&p, &m); }
    case OCW_MSG_AUTH_OK: { ocw_auth_ok m; memset(&m, 0, sizeof m); return ocw_decode_auth_ok(&p, &m); }
    case OCW_MSG_AUTH_CHALLENGE: { ocw_auth_challenge m; memset(&m, 0, sizeof m); return ocw_decode_auth_challenge(&p, &m); }
    case OCW_MSG_WORKSPACE_INFO: { ocw_workspace_info m; memset(&m, 0, sizeof m); return ocw_decode_workspace_info(&p, &m); }
    case OCW_MSG_AUTH_REDIRECT: { ocw_auth_redirect m; memset(&m, 0, sizeof m); return ocw_decode_auth_redirect(&p, &m); }
    case OCW_MSG_AUTH_CONTINUE: { ocw_auth_continue m; memset(&m, 0, sizeof m); return ocw_decode_auth_continue(&p, &m); }
    case OCW_MSG_AUTH_DEVICE: { ocw_auth_device m; memset(&m, 0, sizeof m); return ocw_decode_auth_device(&p, &m); }
    case OCW_MSG_AUTH_DEVICE_TOKEN: { ocw_auth_device_token m; memset(&m, 0, sizeof m); return ocw_decode_auth_device_token(&p, &m); }
    case OCW_MSG_WORKSPACE_ADDRESS: { ocw_workspace_address m; memset(&m, 0, sizeof m); return ocw_decode_workspace_address(&p, &m); }
    case OCW_MSG_CREDENTIAL_RESET: { ocw_credential_reset m; memset(&m, 0, sizeof m); return ocw_decode_credential_reset(&p, &m); }
    case OCW_MSG_SEND_ACK: { ocw_send_ack m; memset(&m, 0, sizeof m); return ocw_decode_send_ack(&p, &m); }
    case OCW_MSG_BROADCAST: { ocw_broadcast m; memset(&m, 0, sizeof m); return ocw_decode_broadcast(&p, &m); }
    case OCW_MSG_MSG_EDITED: { ocw_msg_edited m; memset(&m, 0, sizeof m); return ocw_decode_msg_edited(&p, &m); }
    case OCW_MSG_MSG_DELETED: { ocw_msg_deleted m; memset(&m, 0, sizeof m); return ocw_decode_msg_deleted(&p, &m); }
    case OCW_MSG_REACTION_UPDATED: { ocw_reaction_updated m; memset(&m, 0, sizeof m); return ocw_decode_reaction_updated(&p, &m); }
    case OCW_MSG_THREAD_REPLY: { ocw_thread_reply m; memset(&m, 0, sizeof m); return ocw_decode_thread_reply(&p, &m); }
    case OCW_MSG_THREAD: { ocw_thread m; memset(&m, 0, sizeof m); return ocw_decode_thread(&p, &m); }
    case OCW_MSG_THREAD_META: { ocw_thread_meta m; memset(&m, 0, sizeof m); return ocw_decode_thread_meta(&p, &m); }
    case OCW_MSG_READ_CURSOR: { ocw_read_cursor m; memset(&m, 0, sizeof m); return ocw_decode_read_cursor(&p, &m); }
    case OCW_MSG_PIN_UPDATED: { ocw_pin_updated m; memset(&m, 0, sizeof m); return ocw_decode_pin_updated(&p, &m); }
    case OCW_MSG_PINNED_MSG: { ocw_pinned_msg m; memset(&m, 0, sizeof m); return ocw_decode_pinned_msg(&p, &m); }
    case OCW_MSG_PINS: { ocw_pins m; memset(&m, 0, sizeof m); return ocw_decode_pins(&p, &m); }
    case OCW_MSG_MEMBER_ENTRY: { ocw_member_entry m; memset(&m, 0, sizeof m); return ocw_decode_member_entry(&p, &m); }
    case OCW_MSG_MEMBERS: { ocw_members m; memset(&m, 0, sizeof m); return ocw_decode_members(&p, &m); }
    case OCW_MSG_FILE_ENTRY: { ocw_file_entry m; memset(&m, 0, sizeof m); return ocw_decode_file_entry(&p, &m); }
    case OCW_MSG_FILES: { ocw_files m; memset(&m, 0, sizeof m); return ocw_decode_files(&p, &m); }
    case OCW_MSG_CHANNEL_INFO: { ocw_channel_info m; memset(&m, 0, sizeof m); return ocw_decode_channel_info(&p, &m); }
    case OCW_MSG_WEBHOOK_INFO: { ocw_webhook_info m; memset(&m, 0, sizeof m); return ocw_decode_webhook_info(&p, &m); }
    case OCW_MSG_WEBHOOK_DELETED: { ocw_webhook_deleted m; memset(&m, 0, sizeof m); return ocw_decode_webhook_deleted(&p, &m); }
    case OCW_MSG_PROFILE_INFO: { ocw_profile_info m; memset(&m, 0, sizeof m); return ocw_decode_profile_info(&p, &m); }
    case OCW_MSG_SAVED_UPDATED: { ocw_saved_updated m; memset(&m, 0, sizeof m); return ocw_decode_saved_updated(&p, &m); }
    case OCW_MSG_SAVED_MSG: { ocw_saved_msg m; memset(&m, 0, sizeof m); return ocw_decode_saved_msg(&p, &m); }
    case OCW_MSG_SAVED: { ocw_saved m; memset(&m, 0, sizeof m); return ocw_decode_saved(&p, &m); }
    case OCW_MSG_ACTIVITY_ENTRY: { ocw_activity_entry m; memset(&m, 0, sizeof m); return ocw_decode_activity_entry(&p, &m); }
    case OCW_MSG_ACTIVITY: { ocw_activity m; memset(&m, 0, sizeof m); return ocw_decode_activity(&p, &m); }
    case OCW_MSG_PRESENCE_UPDATE: { ocw_presence_update m; memset(&m, 0, sizeof m); return ocw_decode_presence_update(&p, &m); }
    case OCW_MSG_TYPING_UPDATE: { ocw_typing_update m; memset(&m, 0, sizeof m); return ocw_decode_typing_update(&p, &m); }
    case OCW_MSG_UPLOAD_READY: { ocw_upload_ready m; memset(&m, 0, sizeof m); return ocw_decode_upload_ready(&p, &m); }
    case OCW_MSG_UPLOAD_ACK: { ocw_upload_ack m; memset(&m, 0, sizeof m); return ocw_decode_upload_ack(&p, &m); }
    case OCW_MSG_UPLOAD_OK: { ocw_upload_ok m; memset(&m, 0, sizeof m); return ocw_decode_upload_ok(&p, &m); }
    case OCW_MSG_DOWNLOAD_INFO: { ocw_download_info m; memset(&m, 0, sizeof m); return ocw_decode_download_info(&p, &m); }
    case OCW_MSG_DOWNLOAD_CHUNK: { ocw_download_chunk m; memset(&m, 0, sizeof m); return ocw_decode_download_chunk(&p, &m); }
    case OCW_MSG_DOWNLOAD_END: { ocw_download_end m; memset(&m, 0, sizeof m); return ocw_decode_download_end(&p, &m); }
    case OCW_MSG_CHANNEL_DESCRIPTION: { ocw_channel_description m; memset(&m, 0, sizeof m); return ocw_decode_channel_description(&p, &m); }
    case OCW_MSG_STORAGE_STATUS: { ocw_storage_status m; memset(&m, 0, sizeof m); return ocw_decode_storage_status(&p, &m); }
    case OCW_MSG_CALL_KEY_FOR: { ocw_call_key_for m; memset(&m, 0, sizeof m); return ocw_decode_call_key_for(&p, &m); }
    case OCW_MSG_CALL_MEDIA: { ocw_call_media_pkt m; memset(&m, 0, sizeof m); return ocw_decode_call_media_down(&p, &m); }
    case OCW_MSG_DEVICE_TOKEN_ACK: { ocw_device_token_ack m; memset(&m, 0, sizeof m); return ocw_decode_device_token_ack(&p, &m); }
    case OCW_MSG_CALL_DELETED: { ocw_call_delete m; memset(&m, 0, sizeof m); return ocw_decode_call_delete(&p, &m); }
    case OCW_MSG_DRAFT: { ocw_draft m; memset(&m, 0, sizeof m); return ocw_decode_draft(&p, &m); }
    case OCW_MSG_DRAFTS: { ocw_drafts m; memset(&m, 0, sizeof m); return ocw_decode_drafts(&p, &m); }
    case OCW_MSG_SCHEDULED: { ocw_scheduled m; memset(&m, 0, sizeof m); return ocw_decode_scheduled(&p, &m); }
    case OCW_MSG_SCHEDULED_LIST: { ocw_scheduled_list m; memset(&m, 0, sizeof m); return ocw_decode_scheduled_list(&p, &m); }
    case OCW_MSG_SNOOZE: { ocw_snooze m; memset(&m, 0, sizeof m); return ocw_decode_snooze(&p, &m); }
    case OCW_MSG_THREAD_SUMMARY: { ocw_thread_summary m; memset(&m, 0, sizeof m); return ocw_decode_thread_summary(&p, &m); }
    case OCW_MSG_THREADS: { ocw_threads m; memset(&m, 0, sizeof m); return ocw_decode_threads(&p, &m); }
    case OCW_MSG_UNFURL: { ocw_unfurl m; memset(&m, 0, sizeof m); return ocw_decode_unfurl(&p, &m); }
    case OCW_MSG_FORWARD: { ocw_forward m; memset(&m, 0, sizeof m); return ocw_decode_forward(&p, &m); }
    case OCW_MSG_ACTION: { ocw_action m; memset(&m, 0, sizeof m); return ocw_decode_action(&p, &m); }
    case OCW_MSG_ATTACH_MEDIA_OK: { ocw_attach_media_ok m; memset(&m, 0, sizeof m); return ocw_decode_attach_media_ok(&p, &m); }
    case OCW_MSG_TTS_INFO: { ocw_tts_info m; memset(&m, 0, sizeof m); return ocw_decode_tts_info(&p, &m); }
    case OCW_MSG_AUDIO_INFO: { ocw_audio_info m; memset(&m, 0, sizeof m); return ocw_decode_audio_info(&p, &m); }
    case OCW_MSG_AUDIO_CHUNK: { ocw_audio_chunk m; memset(&m, 0, sizeof m); return ocw_decode_audio_chunk(&p, &m); }
    case OCW_MSG_AUDIO_END: { ocw_audio_end m; memset(&m, 0, sizeof m); return ocw_decode_audio_end(&p, &m); }
    case OCW_MSG_CAPABILITIES: { ocw_capabilities m; memset(&m, 0, sizeof m); return ocw_decode_capabilities(&p, &m); }
    case OCW_MSG_STT_INFO: { ocw_stt_info m; memset(&m, 0, sizeof m); return ocw_decode_stt_info(&p, &m); }
    case OCW_MSG_STT_TEXT: { ocw_stt_text m; memset(&m, 0, sizeof m); return ocw_decode_stt_text(&p, &m); }
    case OCW_MSG_GROUP_DELETED: { ocw_group_ref m; memset(&m, 0, sizeof m); return ocw_decode_group_ref(&p, &m); }
    case OCW_MSG_GROUPS_END: { ocw_groups_end m; memset(&m, 0, sizeof m); return ocw_decode_groups_end(&p, &m); }
    case OCW_MSG_ALERTS_SUMMARY: { ocw_alerts_summary m; memset(&m, 0, sizeof m); return ocw_decode_alerts_summary(&p, &m); }
    case OCW_MSG_MSG_RESTORED: { ocw_broadcast m; memset(&m, 0, sizeof m); return ocw_decode_broadcast(&p, &m); }
    case OCW_MSG_SUMMARY: { ocw_summary m; memset(&m, 0, sizeof m); return ocw_decode_summary(&p, &m); }
    case OCW_MSG_SUMMARY_QUEUED: { ocw_summary_queued m; memset(&m, 0, sizeof m); return ocw_decode_summary_queued(&p, &m); }
    case OCW_MSG_SUMMARY_READY: { ocw_summary_ready m; memset(&m, 0, sizeof m); return ocw_decode_summary_ready(&p, &m); }
    case OCW_MSG_SERVER_BUILD: { ocw_server_build m; memset(&m, 0, sizeof m); return ocw_decode_server_build(&p, &m); }
    case OCW_MSG_PDM_OPENED: { ocw_pdm_opened m; memset(&m, 0, sizeof m); return ocw_decode_pdm_opened(&p, &m); }
    case OCW_MSG_PDM_INVITE: { ocw_pdm_invite m; memset(&m, 0, sizeof m); return ocw_decode_pdm_invite(&p, &m); }
    case OCW_MSG_PDM_HS_FOR: { ocw_pdm_hs m; memset(&m, 0, sizeof m); return ocw_decode_pdm_hs(&p, &m); }
    case OCW_MSG_PDM_MSG: { ocw_pdm_msg m; memset(&m, 0, sizeof m); return ocw_decode_pdm_msg(&p, &m); }
    case OCW_MSG_PDM_END: { ocw_pdm_end m; memset(&m, 0, sizeof m); return ocw_decode_pdm_end(&p, &m); }
    case OCW_MSG_POLL: { ocw_poll_msg m; memset(&m, 0, sizeof m); return ocw_decode_poll(&p, &m); }
    case OCW_MSG_COLLAPSED_UPDATED: { ocw_set_collapsed m; memset(&m, 0, sizeof m); return ocw_decode_set_collapsed(&p, &m); }
    case OCW_MSG_WORKSPACE_SETTINGS: { ocw_workspace_settings m; memset(&m, 0, sizeof m); return ocw_decode_workspace_settings(&p, &m); }
    case OCW_MSG_READ_RECEIPTS: { ocw_read_receipts m; memset(&m, 0, sizeof m); return ocw_decode_read_receipts(&p, &m); }
    case OCW_MSG_MESSAGE_MOVED: { ocw_message_moved m; memset(&m, 0, sizeof m); return ocw_decode_message_moved(&p, &m); }
    case OCW_MSG_FOUND_AT_TIME: { ocw_found_at_time m; memset(&m, 0, sizeof m); return ocw_decode_found_at_time(&p, &m); }
    case OCW_MSG_EXPORT_INFO: { ocw_export_info m; memset(&m, 0, sizeof m); return ocw_decode_export_info(&p, &m); }
    case OCW_MSG_EXPORT_CHUNK: { ocw_export_chunk m; memset(&m, 0, sizeof m); return ocw_decode_export_chunk(&p, &m); }
    case OCW_MSG_EXPORT_END: { ocw_export_end m; memset(&m, 0, sizeof m); return ocw_decode_export_end(&p, &m); }
    case OCW_MSG_PREVIEW_INFO: { ocw_preview_info m; memset(&m, 0, sizeof m); return ocw_decode_preview_info(&p, &m); }
    case OCW_MSG_PREVIEW_CHUNK: { ocw_preview_chunk m; memset(&m, 0, sizeof m); return ocw_decode_preview_chunk(&p, &m); }
    case OCW_MSG_PREVIEW_END: { ocw_preview_end m; memset(&m, 0, sizeof m); return ocw_decode_preview_end(&p, &m); }
    case OCW_MSG_AGENT_TOKEN: { ocw_agent_token m; memset(&m, 0, sizeof m); return ocw_decode_agent_token(&p, &m); }
    case OCW_MSG_CONNECTION_REQUEST: { ocw_connection_request m; memset(&m, 0, sizeof m); return ocw_decode_connection_request(&p, &m); }
    case OCW_MSG_CONNECTION_DECIDED: { ocw_connection_decided m; memset(&m, 0, sizeof m); return ocw_decode_connection_decided(&p, &m); }
    case OCW_MSG_OUTGOING_WEBHOOK_SECRET: { ocw_outgoing_webhook_secret m; memset(&m, 0, sizeof m); return ocw_decode_outgoing_webhook_secret(&p, &m); }
    case OCW_MSG_RELEASE_NOTES: { ocw_release_notes m; memset(&m, 0, sizeof m); return ocw_decode_release_notes(&p, &m); }
    case OCW_MSG_SYNC_DONE: { ocw_sync m; memset(&m, 0, sizeof m); return ocw_decode_sync(&p, &m); }
    case OCW_MSG_TODO: { ocw_todo_msg m; memset(&m, 0, sizeof m); return ocw_decode_todo(&p, &m); }
    case OCW_MSG_USER_UPDATED: { ocw_user_updated m; memset(&m, 0, sizeof m); return ocw_decode_user_updated(&p, &m); }
    case OCW_MSG_INVITE_CREATED: { ocw_invite_created m; memset(&m, 0, sizeof m); return ocw_decode_invite_created(&p, &m); }
    case OCW_MSG_PROFILE_UPDATED: { ocw_profile_updated m; memset(&m, 0, sizeof m); return ocw_decode_profile_updated(&p, &m); }
    case OCW_MSG_INVITE_REVOKED: { ocw_revoke_invite m; memset(&m, 0, sizeof m); return ocw_decode_invite_revoked(&p, &m); }
    case OCW_MSG_BACKFILL_DONE: { ocw_backfill_done m; memset(&m, 0, sizeof m); return ocw_decode_backfill_done(&p, &m); }
    case OCW_MSG_ERROR: { ocw_error m; memset(&m, 0, sizeof m); return ocw_decode_error(&p, &m); }
    case OCW_MSG_REACTIONS: { R(ocw_reaction_entry e); return ocw_decode_reactions(&p, e, OC_FUZZ_ROOM, &n16, &id); }
    case OCW_MSG_CHANNEL_LIST: { R(ocw_channel_list_entry e); return ocw_decode_channel_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_WEBHOOK_LIST: { R(ocw_webhook_list_entry e); return ocw_decode_webhook_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_EMOJI_LIST: { R(ocw_emoji_entry e); return ocw_decode_emoji_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_SESSION_LIST: { R(ocw_session_entry e); return ocw_decode_session_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_FILE_CHANNELS: { R(ocw_file_channel_entry e); return ocw_decode_file_channels(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_NOTIFY_PREFS: { R(ocw_notify_pref_entry e); return ocw_decode_notify_prefs(&p, e, OC_FUZZ_ROOM, &n16, &b8); }
    case OCW_MSG_CLIENT_SETTINGS: { static ocw_client_settings m; R(ocw_client_setting_entry e); return ocw_decode_client_settings(&p, &m, e, OC_FUZZ_ROOM); }
    case OCW_MSG_AUDIT_PAGE: { R(ocw_audit_entry e); return ocw_decode_audit_page(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_CALL_JOINED: { static ocw_call_joined m; R(ocw_call_part e); return ocw_decode_call_joined(&p, &m, e, OC_FUZZ_ROOM); }
    case OCW_MSG_CALL_ROSTER: { static ocw_call_roster m; R(ocw_call_part e); return ocw_decode_call_roster(&p, &m, e, OC_FUZZ_ROOM); }
    case OCW_MSG_CALL_STATE: { static ocw_call_state m; R(uint64_t a); R(uint64_t b); return ocw_decode_call_state(&p, &m, a, OC_FUZZ_ROOM, b, OC_FUZZ_ROOM); }
    case OCW_MSG_CALL_HISTORY_PAGE: { static ocw_call_history_page m; R(ocw_call_hist_entry e); return ocw_decode_call_history_page(&p, &m, e, OC_FUZZ_ROOM); }
    case OCW_MSG_CALL_PAGE: {
        static ocw_call_page m;
        static ocw_call_stay stays[OCW_CALL_PAGE_STAYS];
        static ocw_call_invitee invitees[OCW_CALL_PAGE_INVITEES];
        static ocw_call_event events[OCW_CALL_PAGE_EVENTS];
        static ocw_call_recording recordings[OCW_CALL_PAGE_RECORDINGS];
        static ocw_call_tline lines[OCW_CALL_PAGE_LINES];
        return ocw_decode_call_page(&p, &m, stays, invitees, events, recordings, lines);
    }
    case OCW_MSG_SCHEDULE: { static ocw_schedule m; static ocw_schedule_day d[OCW_SCHEDULE_DAYS]; return ocw_decode_schedule(&p, &m, d); }
    case OCW_MSG_ALERT_PREFS: { static ocw_slice terms[255]; static uint64_t people[255]; return ocw_decode_alert_prefs(&p, terms, 255, &n8, people, 255, &b8b); }
    case OCW_MSG_GROUP_INFO: { static ocw_group_info m; R(uint64_t e); return ocw_decode_group_info(&p, &m, e, OC_FUZZ_ROOM); }
    case OCW_MSG_CHANNEL_GROUPS: { static ocw_channel_groups m; R(uint64_t e); return ocw_decode_channel_groups(&p, &m, e, OC_FUZZ_ROOM); }
    case OCW_MSG_CHANNEL_VIA_GROUP: { static ocw_channel_via_group m; R(uint64_t e); return ocw_decode_channel_via_group(&p, &m, e, OC_FUZZ_ROOM); }
    case OCW_MSG_ALERTS: { static ocw_alerts m; R(ocw_alert e); return ocw_decode_alerts(&p, &m, e, OC_FUZZ_ROOM); }
    case OCW_MSG_POLL_VOTERS: { R(ocw_poll_voter e); return ocw_decode_poll_voters(&p, e, OC_FUZZ_ROOM, &n16, &id); }
    case OCW_MSG_USAGE: {
        static ocw_usage m;
        static ocw_usage_day days[OCW_USAGE_MAX_DAYS];
        static ocw_usage_week weeks[OCW_USAGE_MAX_WEEKS];
        static ocw_usage_channel channels[OCW_USAGE_TOP_CHANNELS];
        return ocw_decode_usage(&p, &m, days, weeks, channels);
    }
    case OCW_MSG_MUTED_USERS: { static uint64_t ids[OCW_MAX_MUTED_USERS]; return ocw_decode_muted_users(&p, ids, &n16); }
    case OCW_MSG_BLOCKS: { static uint64_t ids[OCW_MAX_BLOCKS]; return ocw_decode_blocks(&p, &b8, ids, &n16); }
    case OCW_MSG_BLOCK_LIST: { static ocw_block_entry e[OCW_BLOCK_LIST_MAX]; return ocw_decode_block_list(&p, e, &n16); }
    case OCW_MSG_PROFILE_FIELDS: { static ocw_profile_field e[OCW_MAX_PROFILE_FIELDS]; return ocw_decode_profile_fields(&p, e, &n8); }
    case OCW_MSG_AGENT_TOKEN_LIST: { R(ocw_agent_token_entry e); return ocw_decode_agent_token_list(&p, &id, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_CONNECTION_LIST: { R(ocw_connection_entry e); return ocw_decode_connection_list(&p, &b8, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_OUTGOING_WEBHOOK_LIST: { R(ocw_outgoing_webhook_entry e); return ocw_decode_outgoing_webhook_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_USER_LIST: { R(ocw_user_list_entry e); return ocw_decode_user_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_INVITE_LIST: { R(ocw_invite_entry e); return ocw_decode_invite_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_SEARCH_RESULTS: { R(ocw_search_result_entry e); return ocw_decode_search_results(&p, e, OC_FUZZ_ROOM, &n16, &b8); }
    case OCW_MSG_MENTION_UNRESOLVED: { static ocw_mention_unresolved m; memset(&m, 0, sizeof m); return ocw_decode_mention_unresolved(&p, &m); }
    case OCW_MSG_MENTION_UNRESOLVED_MORE: { static ocw_mention_unresolved_more m; memset(&m, 0, sizeof m); return ocw_decode_mention_unresolved_more(&p, &m); }
    case OCW_MSG_ALT_TEXT: { static ocw_alt_text m; memset(&m, 0, sizeof m); return ocw_decode_alt_text(&p, &m); }
    case OCW_MSG_BOOKMARKS: { static ocw_bookmarks m; memset(&m, 0, sizeof m); return ocw_decode_bookmarks(&p, &m); }
    case OCW_MSG_DM_CONVERSION: { static ocw_dm_conversion m; memset(&m, 0, sizeof m); return ocw_decode_dm_conversion(&p, &m); }
    case OCW_MSG_HEAVY_QUEUED: { static ocw_heavy_queued m; memset(&m, 0, sizeof m); return ocw_decode_heavy_queued(&p, &m); }
    case OCW_MSG_TODO_ITEM: { static ocw_todo_item m; memset(&m, 0, sizeof m); return ocw_decode_todo_item(&p, &m); }
    case OCW_MSG_RECAP: { static ocw_recap m; memset(&m, 0, sizeof m); return ocw_decode_recap(&p, &m); }
    case OCW_MSG_SEARCH_CHANNEL_INFO: { static ocw_search_channel_info m; memset(&m, 0, sizeof m); return ocw_decode_search_channel_info(&p, &m); }
    case OCW_MSG_FILE_ACCESS_INFO: { static ocw_file_access_info m; memset(&m, 0, sizeof m); return ocw_decode_file_access_info(&p, &m); }
    case OCW_MSG_INVITEE_JOINED: { static ocw_invitee_joined m; memset(&m, 0, sizeof m); return ocw_decode_invitee_joined(&p, &m); }
    case OCW_MSG_SNIPPET_EDITED: { static ocw_snippet_edited m; memset(&m, 0, sizeof m); return ocw_decode_snippet_edited(&p, &m); }
    case OCW_MSG_SIDEBAR_SUGGESTIONS: { static ocw_sidebar_suggestions m; memset(&m, 0, sizeof m); return ocw_decode_sidebar_suggestions(&p, &m); }
    case OCW_MSG_CALL_CAPTION: { static ocw_call_caption m; memset(&m, 0, sizeof m); return ocw_decode_call_caption(&p, &m); }
    case OCW_MSG_EMAIL_PREFS: { static ocw_email_prefs m; memset(&m, 0, sizeof m); return ocw_decode_email_prefs(&p, &m); }
    case OCW_MSG_MAIL_ADDRESS_INFO: { static ocw_mail_address_info m; memset(&m, 0, sizeof m); return ocw_decode_mail_address_info(&p, &m); }
    case OCW_MSG_PREVIEW_PAGE_INFO: { static ocw_preview_page_info m; memset(&m, 0, sizeof m); return ocw_decode_preview_page_info(&p, &m); }
    case OCW_MSG_APP_INFO: { static ocw_app_info m; memset(&m, 0, sizeof m); return ocw_decode_app_info(&p, &m); }
    case OCW_MSG_APPS_END: { static ocw_apps_end m; memset(&m, 0, sizeof m); return ocw_decode_apps_end(&p, &m); }
    case OCW_MSG_APP_SECRETS: { static ocw_app_secrets m; memset(&m, 0, sizeof m); return ocw_decode_app_secrets(&p, &m); }
    case OCW_MSG_APP_REFUSED: { static ocw_app_refused m; memset(&m, 0, sizeof m); return ocw_decode_app_refused(&p, &m); }
    case OCW_MSG_APP_CODE_INFO: { static ocw_app_code_info m; memset(&m, 0, sizeof m); return ocw_decode_app_code_info(&p, &m); }
    case OCW_MSG_EPHEMERAL: { static ocw_ephemeral m; memset(&m, 0, sizeof m); return ocw_decode_ephemeral(&p, &m); }
    case OCW_MSG_MESSAGE_BLOCKS: { static ocw_message_blocks m; memset(&m, 0, sizeof m); return ocw_decode_message_blocks(&p, &m); }
    case OCW_MSG_APP_VIEW: { static ocw_app_view m; memset(&m, 0, sizeof m); return ocw_decode_app_view(&p, &m); }
    case OCW_MSG_APP_HOOK: { static ocw_app_hook m; memset(&m, 0, sizeof m); return ocw_decode_app_hook(&p, &m); }
    case OCW_MSG_APP_OPTIONS: { static ocw_app_options m; memset(&m, 0, sizeof m); return ocw_decode_app_options(&p, &m); }
    case OCW_MSG_REMINDERS: { R(ocw_reminder_entry e); return ocw_decode_reminders(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_DELETED_FILES: { R(ocw_deleted_file e); return ocw_decode_deleted_files(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_LINKIFIERS: { R(ocw_linkifier_entry e); return ocw_decode_linkifiers(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_FILE_FOLDERS: { R(ocw_file_folder_entry e); return ocw_decode_file_folders(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_APP_DELEGATES: { R(ocw_app_delegate_entry e); return ocw_decode_app_delegates(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_APP_GRANTS: { R(ocw_app_grant_entry e); return ocw_decode_app_grants(&p, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_SEARCH_EXCLUDED: { static uint64_t ids[OCW_MAX_SEARCH_EXCLUDED]; return ocw_decode_search_excluded(&p, ids, &n16); }
    case OCW_MSG_MESSAGE_VERSIONS: { ocw_message_versions m; memset(&m, 0, sizeof m); R(ocw_message_version e); return ocw_decode_message_versions(&p, &m, e, OC_FUZZ_ROOM); }
    case OCW_MSG_TODOS: { uint32_t n = 0; return ocw_decode_todos(&p, &n); }
    case OCW_MSG_CALL_TRANSCRIPTION: { ocw_call_transcription m; memset(&m, 0, sizeof m); R(uint64_t e); return ocw_decode_call_transcription(&p, &m, e, OC_FUZZ_ROOM); }
    case OCW_MSG_CHANNEL_FEEDS: { R(ocw_channel_feed_entry e); return ocw_decode_channel_feeds(&p, &id, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_APP_COMMANDS: { R(ocw_app_command_entry e); return ocw_decode_app_commands(&p, &id, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_APP_LINKS: { R(ocw_app_link_entry e); return ocw_decode_app_links(&p, &b8, e, OC_FUZZ_ROOM, &n16); }
    case OCW_MSG_CONVERSATION_CLOSED: { ocw_set_closed m; memset(&m, 0, sizeof m); return ocw_decode_set_closed(&p, &m); }
    case OCW_MSG_CLOCK_ADVANCE_DONE: { ocw_sync m; memset(&m, 0, sizeof m); return ocw_decode_sync(&p, &m); }   /* to a test, its hooks on */
    default:
        return OC_FUZZ_NOT_SENT;
    }
}
#undef R

#endif /* OC_FUZZ_H */
