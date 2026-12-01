/* Every payload decoder, each over its own reader (tests/fuzz/fuzz.h). Shared
 * by the libFuzzer harnesses under tests/fuzz/, so a new message type is added
 * here once. */

#include "fuzz.h"

#include <string.h>

void oc_fuzz_decode_all(const uint8_t *buf, size_t len, oc_fuzz_bad_fn bad) {
    oc_rbuf p;
    oc_result rc;
    (void)rc;

    #define D(call) do { oc_rbuf_init(&p, buf, len); rc = (call); \
        if (rc != OC_OK && rc != OC_E_MALFORMED) bad(#call); } while (0)

    oc_hello hello; D(oc_decode_hello(&p, &hello));
    oc_welcome wel; D(oc_decode_welcome(&p, &wel));
    oc_reject rej; D(oc_decode_reject(&p, &rej));
    oc_auth_challenge ac; D(oc_decode_auth_challenge(&p, &ac));
    oc_auth au; D(oc_decode_auth(&p, &au));
    oc_auth_ok aok; D(oc_decode_auth_ok(&p, &aok));
    oc_logout lo; D(oc_decode_logout(&p, &lo));
    oc_send s = {0}; D(oc_decode_send(&p, &s));
    oc_send_ack sa; D(oc_decode_send_ack(&p, &sa));
    oc_broadcast b; D(oc_decode_broadcast(&p, &b));
    oc_client_ack ca; D(oc_decode_client_ack(&p, &ca));
    oc_edit ed; D(oc_decode_edit(&p, &ed));
    oc_delete de; D(oc_decode_delete(&p, &de));
    oc_msg_edited me; D(oc_decode_msg_edited(&p, &me));
    oc_msg_deleted md; D(oc_decode_msg_deleted(&p, &md));
    oc_react rc2; D(oc_decode_react(&p, &rc2));
    oc_reaction_updated ru; D(oc_decode_reaction_updated(&p, &ru));
    oc_list_reactions lr; D(oc_decode_list_reactions(&p, &lr));
    oc_send_reply sr = {0}; D(oc_decode_send_reply(&p, &sr));
    oc_thread_reply tr = {0}; D(oc_decode_thread_reply(&p, &tr));
    oc_list_thread lt; D(oc_decode_list_thread(&p, &lt));
    oc_thread th; D(oc_decode_thread(&p, &th));
    oc_thread_meta tm; D(oc_decode_thread_meta(&p, &tm));
    oc_create_channel cc; D(oc_decode_create_channel(&p, &cc));
    oc_channel_info ci; D(oc_decode_channel_info(&p, &ci));
    oc_channel_ref cr; D(oc_decode_join_channel(&p, &cr));
    oc_channel_member_op cm; D(oc_decode_invite_to_channel(&p, &cm));
    oc_set_role srr; D(oc_decode_set_role(&p, &srr));
    oc_invite_user iu; D(oc_decode_invite_user(&p, &iu));
    oc_remove_user rmu; D(oc_decode_remove_user(&p, &rmu));
    oc_user_updated uu; D(oc_decode_user_updated(&p, &uu));
    oc_invite_created ic; D(oc_decode_invite_created(&p, &ic));
    oc_backfill_done bd; D(oc_decode_backfill_done(&p, &bd));
    oc_error er; D(oc_decode_error(&p, &er));
    oc_open_dm odm; D(oc_decode_open_dm(&p, &odm));
    oc_set_presence sp; D(oc_decode_set_presence(&p, &sp));
    oc_presence_update pu; D(oc_decode_presence_update(&p, &pu));
    oc_typing ty; D(oc_decode_typing(&p, &ty));
    oc_typing_update tu2; D(oc_decode_typing_update(&p, &tu2));
    oc_set_notify_pref snp; D(oc_decode_set_notify_pref(&p, &snp));
    D(oc_decode_list_notify_prefs(&p));
    { oc_notify_pref_entry ne[4]; uint16_t nc = 0;
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_notify_prefs(&p, ne, 4, &nc, NULL);
      if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_notify_prefs"); }
    { oc_schedule sc; oc_schedule_day days[OC_SCHEDULE_DAYS];
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_schedule(&p, &sc, days); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_schedule"); }
    { oc_slice terms[8]; uint8_t nt = 0; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_set_keywords(&p, terms, 8, &nt); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_set_keywords"); }
    { oc_post_poll pp; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_post_poll(&p, &pp); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_post_poll"); }
    { oc_vote vo; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_vote(&p, &vo); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_vote"); }
    { oc_poll_msg po; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_poll(&p, &po); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_poll"); }
    { oc_edit_poll ep; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_edit_poll(&p, &ep); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_edit_poll"); }
    { oc_get_profile gp; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_get_profile(&p, &gp); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_get_profile"); }
    { oc_set_collapsed sc; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_set_collapsed(&p, &sc); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_set_collapsed"); }
    { oc_list_poll_voters lv; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_list_poll_voters(&p, &lv); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_list_poll_voters"); }
    { oc_poll_voter pv[4]; uint16_t npv = 0; uint64_t pmid = 0; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_poll_voters(&p, pv, 4, &npv, &pmid); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_poll_voters"); }
    { uint64_t pe[8]; uint8_t np = 0; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_set_priority(&p, pe, 8, &np); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_set_priority"); }
    { oc_slice terms[8]; uint8_t nt = 0; uint64_t pe[8]; uint8_t np = 0;
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_alert_prefs(&p, terms, 8, &nt, pe, 8, &np);
      if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_alert_prefs"); }
    { oc_snooze sn; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_snooze(&p, &sn); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_snooze"); }
    oc_call_join cj; D(oc_decode_call_join(&p, &cj));
    { oc_call_start cst; uint64_t inv[4]; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_call_start(&p, &cst, inv, 4); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_call_start"); }
    oc_call_subject csu; D(oc_decode_call_subject(&p, &csu));
    oc_call_history chi; D(oc_decode_call_history(&p, &chi));
    { oc_call_history_page chp; oc_call_hist_entry che[4]; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_call_history_page(&p, &chp, che, 4); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_call_history_page"); }
    oc_call_detail cdt; D(oc_decode_call_detail(&p, &cdt));
    { static oc_call_stay a1[OC_CALL_PAGE_STAYS]; static oc_call_invitee a2[OC_CALL_PAGE_INVITEES];
      static oc_call_event a3[OC_CALL_PAGE_EVENTS]; static oc_call_recording a4[OC_CALL_PAGE_RECORDINGS];
      static oc_call_tline a5[OC_CALL_PAGE_LINES]; oc_call_page cpg; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_call_page(&p, &cpg, a1, a2, a3, a4, a5); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_call_page"); }
    oc_call_delete cdl; D(oc_decode_call_delete(&p, &cdl));
    oc_call_record crc; D(oc_decode_call_record(&p, &crc));
    oc_call_leave cle; D(oc_decode_call_leave(&p, &cle));
    { oc_call_joined jn; oc_call_part pr[4]; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_call_joined(&p, &jn, pr, 4); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_call_joined"); }
    { oc_call_roster ros; oc_call_part pr[4]; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_call_roster(&p, &ros, pr, 4); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_call_roster"); }
    { oc_call_invite ci; uint64_t us[4]; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_call_invite(&p, &ci, us, 4); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_call_invite"); }
    oc_call_decline cdc; D(oc_decode_call_decline(&p, &cdc));
    oc_call_end cen; D(oc_decode_call_end(&p, &cen));
    { oc_call_state cs; uint64_t pp[4], ii[4]; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_call_state(&p, &cs, pp, 4, ii, 4); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_call_state"); }
    { oc_call_key ck; oc_call_key_entry ke[4]; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_call_key(&p, &ck, ke, 4); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_call_key"); }
    oc_call_key_for ckf; D(oc_decode_call_key_for(&p, &ckf));
    oc_pdm_open po; D(oc_decode_pdm_open(&p, &po));
    oc_pdm_opened pod; D(oc_decode_pdm_opened(&p, &pod));
    oc_pdm_invite pin; D(oc_decode_pdm_invite(&p, &pin));
    oc_pdm_hs phs; D(oc_decode_pdm_hs(&p, &phs));
    oc_pdm_msg pmsg; D(oc_decode_pdm_msg(&p, &pmsg));
    oc_pdm_end pend; D(oc_decode_pdm_end(&p, &pend));
    oc_call_share csh; D(oc_decode_call_share(&p, &csh));
    oc_call_media_pkt cmu; D(oc_decode_call_media_up(&p, &cmu));
    oc_call_media_pkt cmd; D(oc_decode_call_media_down(&p, &cmd));
    oc_call_camera ccam; D(oc_decode_call_camera(&p, &ccam));
    { oc_call_video_sub cvs; uint64_t vu[4]; oc_rbuf_init(&p, buf, len);
      rc = oc_decode_call_video_sub(&p, &cvs, vu, 4); if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_call_video_sub"); }
    oc_list_files lfz; D(oc_decode_list_files(&p, &lfz));
    oc_file_entry fez; D(oc_decode_file_entry(&p, &fez));
    oc_files fsz;      D(oc_decode_files(&p, &fsz));
    oc_upload_begin ub; D(oc_decode_upload_begin(&p, &ub));
    oc_upload_ready urd; D(oc_decode_upload_ready(&p, &urd));
    oc_upload_chunk uc; D(oc_decode_upload_chunk(&p, &uc));
    oc_upload_ack uak; D(oc_decode_upload_ack(&p, &uak));
    oc_upload_end ue2; D(oc_decode_upload_end(&p, &ue2));
    oc_upload_ok uok; D(oc_decode_upload_ok(&p, &uok));
    oc_download_begin db; D(oc_decode_download_begin(&p, &db));
    oc_download_info di; D(oc_decode_download_info(&p, &di));
    oc_download_chunk dc; D(oc_decode_download_chunk(&p, &dc));
    oc_download_end den; D(oc_decode_download_end(&p, &den));
    oc_preview_begin pvb; D(oc_decode_preview_begin(&p, &pvb));
    oc_preview_info pvi; D(oc_decode_preview_info(&p, &pvi));
    oc_preview_chunk pvc; D(oc_decode_preview_chunk(&p, &pvc));
    oc_preview_end pve; D(oc_decode_preview_end(&p, &pve));
    oc_create_agent cag; D(oc_decode_create_agent(&p, &cag));
    oc_agent_token agt; D(oc_decode_agent_token(&p, &agt));
    oc_remove_agent rag; D(oc_decode_remove_agent(&p, &rag));
    oc_mint_agent_token mat; D(oc_decode_mint_agent_token(&p, &mat));
    oc_list_agent_tokens lat; D(oc_decode_list_agent_tokens(&p, &lat));
    oc_revoke_agent_token rat; D(oc_decode_revoke_agent_token(&p, &rat));
    oc_create_outgoing_webhook cow; D(oc_decode_create_outgoing_webhook(&p, &cow));
    oc_outgoing_webhook_secret ows; D(oc_decode_outgoing_webhook_secret(&p, &ows));
    oc_release_notes_get rng; D(oc_decode_release_notes_get(&p, &rng));
    oc_release_notes rnn; D(oc_decode_release_notes(&p, &rnn));
    oc_set_outgoing_webhook sow; D(oc_decode_set_outgoing_webhook(&p, &sow));
    oc_delete_outgoing_webhook dow; D(oc_decode_delete_outgoing_webhook(&p, &dow));
    { oc_outgoing_webhook_entry we2[2]; uint16_t nc = 0;
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_outgoing_webhook_list(&p, we2, 2, &nc);
      if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_outgoing_webhook_list"); }
    { oc_agent_token_entry te[4]; uint16_t nc = 0; uint64_t aid = 0;
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_agent_token_list(&p, &aid, te, 4, &nc);
      if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_agent_token_list"); }
    oc_connection_code ccd; D(oc_decode_connection_code(&p, &ccd));
    oc_connection_request crq; D(oc_decode_connection_request(&p, &crq));
    oc_connection_decide cnd; D(oc_decode_connection_decide(&p, &cnd));
    oc_connection_decided cnx; D(oc_decode_connection_decided(&p, &cnx));
    oc_list_connections lcn; D(oc_decode_list_connections(&p, &lcn));
    oc_revoke_connection rcn; D(oc_decode_revoke_connection(&p, &rcn));
    { oc_connection_entry ce[4]; uint16_t nc = 0; uint8_t all = 0;
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_connection_list(&p, &all, ce, 4, &nc);
      if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_connection_list"); }
    oc_transfer_cancel tc; D(oc_decode_transfer_cancel(&p, &tc));
    oc_create_webhook cwh; D(oc_decode_create_webhook(&p, &cwh));
    D(oc_decode_list_groups(&p));
    oc_create_group cgr; D(oc_decode_create_group(&p, &cgr));
    oc_update_group ugr; D(oc_decode_update_group(&p, &ugr));
    oc_group_ref grf; D(oc_decode_group_ref(&p, &grf));
    static oc_group_members_op gmo; D(oc_decode_group_members_op(&p, &gmo));
    static uint64_t gmem[OC_MAX_GROUP_MEMBERS]; oc_group_info gin;
    D(oc_decode_group_info(&p, &gin, gmem, OC_MAX_GROUP_MEMBERS));
    oc_groups_end gend; D(oc_decode_groups_end(&p, &gend));
    oc_channel_group_op cgo; D(oc_decode_channel_group_op(&p, &cgo));
    uint64_t vids[OC_MAX_MEMBER_LIST]; oc_channel_via_group cvg;
    D(oc_decode_channel_via_group(&p, &cvg, vids, OC_MAX_MEMBER_LIST));
    oc_mention_unresolved_more umo; D(oc_decode_mention_unresolved_more(&p, &umo));
    uint64_t cgids[OC_MAX_CHANNEL_GROUPS]; oc_channel_groups cgs;
    D(oc_decode_channel_groups(&p, &cgs, cgids, OC_MAX_CHANNEL_GROUPS));
    oc_webhook_info whi; D(oc_decode_webhook_info(&p, &whi));
    oc_list_webhooks lwh; D(oc_decode_list_webhooks(&p, &lwh));
    oc_delete_webhook dwh; D(oc_decode_delete_webhook(&p, &dwh));
    oc_webhook_deleted wdh; D(oc_decode_webhook_deleted(&p, &wdh));
    { oc_webhook_list_entry we[4]; uint16_t nc = 0;
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_webhook_list(&p, we, 4, &nc);
      if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_webhook_list"); }

    /* Array/paging decoders with small caller buffers. */
    { oc_cursor cur[4]; uint16_t nc = 0;
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_backfill_request(&p, cur, 4, &nc);
      if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_backfill_request"); }
    { oc_channel_list_entry ce[4]; uint16_t nc = 0;
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_channel_list(&p, ce, 4, &nc);
      if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_channel_list"); }
    { oc_user_list_entry ue[4]; uint16_t nc = 0;
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_user_list(&p, ue, 4, &nc);
      if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_user_list"); }
    { oc_reaction_entry re[4]; uint16_t nc = 0; uint64_t mid = 0;
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_reactions(&p, re, 4, &nc, &mid);
      if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_reactions"); }
    { oc_search_result_entry se[4]; uint16_t nc = 0; uint8_t tr2 = 0;
      oc_rbuf_init(&p, buf, len);
      rc = oc_decode_search_results(&p, se, 4, &nc, &tr2);
      if (rc != OC_OK && rc != OC_E_MALFORMED) bad("oc_decode_search_results"); }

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
int oc_fuzz_decode_server(uint16_t type, const uint8_t *buf, size_t len) {
    oc_rbuf p;
    oc_rbuf_init(&p, buf, len);
    uint16_t n16 = 0; uint8_t n8 = 0, b8 = 0, b8b = 0; uint64_t id = 0;
    switch (type) {
    case OC_MSG_WELCOME: { oc_welcome m; memset(&m, 0, sizeof m); return oc_decode_welcome(&p, &m); }
    case OC_MSG_REJECT: { oc_reject m; memset(&m, 0, sizeof m); return oc_decode_reject(&p, &m); }
    case OC_MSG_AUTH_OK: { oc_auth_ok m; memset(&m, 0, sizeof m); return oc_decode_auth_ok(&p, &m); }
    case OC_MSG_AUTH_CHALLENGE: { oc_auth_challenge m; memset(&m, 0, sizeof m); return oc_decode_auth_challenge(&p, &m); }
    case OC_MSG_WORKSPACE_INFO: { oc_workspace_info m; memset(&m, 0, sizeof m); return oc_decode_workspace_info(&p, &m); }
    case OC_MSG_AUTH_REDIRECT: { oc_auth_redirect m; memset(&m, 0, sizeof m); return oc_decode_auth_redirect(&p, &m); }
    case OC_MSG_AUTH_CONTINUE: { oc_auth_continue m; memset(&m, 0, sizeof m); return oc_decode_auth_continue(&p, &m); }
    case OC_MSG_AUTH_DEVICE: { oc_auth_device m; memset(&m, 0, sizeof m); return oc_decode_auth_device(&p, &m); }
    case OC_MSG_AUTH_DEVICE_TOKEN: { oc_auth_device_token m; memset(&m, 0, sizeof m); return oc_decode_auth_device_token(&p, &m); }
    case OC_MSG_WORKSPACE_ADDRESS: { oc_workspace_address m; memset(&m, 0, sizeof m); return oc_decode_workspace_address(&p, &m); }
    case OC_MSG_CREDENTIAL_RESET: { oc_credential_reset m; memset(&m, 0, sizeof m); return oc_decode_credential_reset(&p, &m); }
    case OC_MSG_SEND_ACK: { oc_send_ack m; memset(&m, 0, sizeof m); return oc_decode_send_ack(&p, &m); }
    case OC_MSG_BROADCAST: { oc_broadcast m; memset(&m, 0, sizeof m); return oc_decode_broadcast(&p, &m); }
    case OC_MSG_MSG_EDITED: { oc_msg_edited m; memset(&m, 0, sizeof m); return oc_decode_msg_edited(&p, &m); }
    case OC_MSG_MSG_DELETED: { oc_msg_deleted m; memset(&m, 0, sizeof m); return oc_decode_msg_deleted(&p, &m); }
    case OC_MSG_REACTION_UPDATED: { oc_reaction_updated m; memset(&m, 0, sizeof m); return oc_decode_reaction_updated(&p, &m); }
    case OC_MSG_THREAD_REPLY: { oc_thread_reply m; memset(&m, 0, sizeof m); return oc_decode_thread_reply(&p, &m); }
    case OC_MSG_THREAD: { oc_thread m; memset(&m, 0, sizeof m); return oc_decode_thread(&p, &m); }
    case OC_MSG_THREAD_META: { oc_thread_meta m; memset(&m, 0, sizeof m); return oc_decode_thread_meta(&p, &m); }
    case OC_MSG_READ_CURSOR: { oc_read_cursor m; memset(&m, 0, sizeof m); return oc_decode_read_cursor(&p, &m); }
    case OC_MSG_PIN_UPDATED: { oc_pin_updated m; memset(&m, 0, sizeof m); return oc_decode_pin_updated(&p, &m); }
    case OC_MSG_PINNED_MSG: { oc_pinned_msg m; memset(&m, 0, sizeof m); return oc_decode_pinned_msg(&p, &m); }
    case OC_MSG_PINS: { oc_pins m; memset(&m, 0, sizeof m); return oc_decode_pins(&p, &m); }
    case OC_MSG_MEMBER_ENTRY: { oc_member_entry m; memset(&m, 0, sizeof m); return oc_decode_member_entry(&p, &m); }
    case OC_MSG_MEMBERS: { oc_members m; memset(&m, 0, sizeof m); return oc_decode_members(&p, &m); }
    case OC_MSG_FILE_ENTRY: { oc_file_entry m; memset(&m, 0, sizeof m); return oc_decode_file_entry(&p, &m); }
    case OC_MSG_FILES: { oc_files m; memset(&m, 0, sizeof m); return oc_decode_files(&p, &m); }
    case OC_MSG_CHANNEL_INFO: { oc_channel_info m; memset(&m, 0, sizeof m); return oc_decode_channel_info(&p, &m); }
    case OC_MSG_WEBHOOK_INFO: { oc_webhook_info m; memset(&m, 0, sizeof m); return oc_decode_webhook_info(&p, &m); }
    case OC_MSG_WEBHOOK_DELETED: { oc_webhook_deleted m; memset(&m, 0, sizeof m); return oc_decode_webhook_deleted(&p, &m); }
    case OC_MSG_PROFILE_INFO: { oc_profile_info m; memset(&m, 0, sizeof m); return oc_decode_profile_info(&p, &m); }
    case OC_MSG_SAVED_UPDATED: { oc_saved_updated m; memset(&m, 0, sizeof m); return oc_decode_saved_updated(&p, &m); }
    case OC_MSG_SAVED_MSG: { oc_saved_msg m; memset(&m, 0, sizeof m); return oc_decode_saved_msg(&p, &m); }
    case OC_MSG_SAVED: { oc_saved m; memset(&m, 0, sizeof m); return oc_decode_saved(&p, &m); }
    case OC_MSG_ACTIVITY_ENTRY: { oc_activity_entry m; memset(&m, 0, sizeof m); return oc_decode_activity_entry(&p, &m); }
    case OC_MSG_ACTIVITY: { oc_activity m; memset(&m, 0, sizeof m); return oc_decode_activity(&p, &m); }
    case OC_MSG_PRESENCE_UPDATE: { oc_presence_update m; memset(&m, 0, sizeof m); return oc_decode_presence_update(&p, &m); }
    case OC_MSG_TYPING_UPDATE: { oc_typing_update m; memset(&m, 0, sizeof m); return oc_decode_typing_update(&p, &m); }
    case OC_MSG_UPLOAD_READY: { oc_upload_ready m; memset(&m, 0, sizeof m); return oc_decode_upload_ready(&p, &m); }
    case OC_MSG_UPLOAD_ACK: { oc_upload_ack m; memset(&m, 0, sizeof m); return oc_decode_upload_ack(&p, &m); }
    case OC_MSG_UPLOAD_OK: { oc_upload_ok m; memset(&m, 0, sizeof m); return oc_decode_upload_ok(&p, &m); }
    case OC_MSG_DOWNLOAD_INFO: { oc_download_info m; memset(&m, 0, sizeof m); return oc_decode_download_info(&p, &m); }
    case OC_MSG_DOWNLOAD_CHUNK: { oc_download_chunk m; memset(&m, 0, sizeof m); return oc_decode_download_chunk(&p, &m); }
    case OC_MSG_DOWNLOAD_END: { oc_download_end m; memset(&m, 0, sizeof m); return oc_decode_download_end(&p, &m); }
    case OC_MSG_CHANNEL_DESCRIPTION: { oc_channel_description m; memset(&m, 0, sizeof m); return oc_decode_channel_description(&p, &m); }
    case OC_MSG_STORAGE_STATUS: { oc_storage_status m; memset(&m, 0, sizeof m); return oc_decode_storage_status(&p, &m); }
    case OC_MSG_CALL_KEY_FOR: { oc_call_key_for m; memset(&m, 0, sizeof m); return oc_decode_call_key_for(&p, &m); }
    case OC_MSG_CALL_MEDIA: { oc_call_media_pkt m; memset(&m, 0, sizeof m); return oc_decode_call_media_down(&p, &m); }
    case OC_MSG_DEVICE_TOKEN_ACK: { oc_device_token_ack m; memset(&m, 0, sizeof m); return oc_decode_device_token_ack(&p, &m); }
    case OC_MSG_CALL_DELETED: { oc_call_delete m; memset(&m, 0, sizeof m); return oc_decode_call_delete(&p, &m); }
    case OC_MSG_DRAFT: { oc_draft m; memset(&m, 0, sizeof m); return oc_decode_draft(&p, &m); }
    case OC_MSG_DRAFTS: { oc_drafts m; memset(&m, 0, sizeof m); return oc_decode_drafts(&p, &m); }
    case OC_MSG_SCHEDULED: { oc_scheduled m; memset(&m, 0, sizeof m); return oc_decode_scheduled(&p, &m); }
    case OC_MSG_SCHEDULED_LIST: { oc_scheduled_list m; memset(&m, 0, sizeof m); return oc_decode_scheduled_list(&p, &m); }
    case OC_MSG_SNOOZE: { oc_snooze m; memset(&m, 0, sizeof m); return oc_decode_snooze(&p, &m); }
    case OC_MSG_THREAD_SUMMARY: { oc_thread_summary m; memset(&m, 0, sizeof m); return oc_decode_thread_summary(&p, &m); }
    case OC_MSG_THREADS: { oc_threads m; memset(&m, 0, sizeof m); return oc_decode_threads(&p, &m); }
    case OC_MSG_UNFURL: { oc_unfurl m; memset(&m, 0, sizeof m); return oc_decode_unfurl(&p, &m); }
    case OC_MSG_FORWARD: { oc_forward m; memset(&m, 0, sizeof m); return oc_decode_forward(&p, &m); }
    case OC_MSG_ACTION: { oc_action m; memset(&m, 0, sizeof m); return oc_decode_action(&p, &m); }
    case OC_MSG_ATTACH_MEDIA_OK: { oc_attach_media_ok m; memset(&m, 0, sizeof m); return oc_decode_attach_media_ok(&p, &m); }
    case OC_MSG_TTS_INFO: { oc_tts_info m; memset(&m, 0, sizeof m); return oc_decode_tts_info(&p, &m); }
    case OC_MSG_AUDIO_INFO: { oc_audio_info m; memset(&m, 0, sizeof m); return oc_decode_audio_info(&p, &m); }
    case OC_MSG_AUDIO_CHUNK: { oc_audio_chunk m; memset(&m, 0, sizeof m); return oc_decode_audio_chunk(&p, &m); }
    case OC_MSG_AUDIO_END: { oc_audio_end m; memset(&m, 0, sizeof m); return oc_decode_audio_end(&p, &m); }
    case OC_MSG_CAPABILITIES: { oc_capabilities m; memset(&m, 0, sizeof m); return oc_decode_capabilities(&p, &m); }
    case OC_MSG_STT_INFO: { oc_stt_info m; memset(&m, 0, sizeof m); return oc_decode_stt_info(&p, &m); }
    case OC_MSG_STT_TEXT: { oc_stt_text m; memset(&m, 0, sizeof m); return oc_decode_stt_text(&p, &m); }
    case OC_MSG_GROUP_DELETED: { oc_group_ref m; memset(&m, 0, sizeof m); return oc_decode_group_ref(&p, &m); }
    case OC_MSG_GROUPS_END: { oc_groups_end m; memset(&m, 0, sizeof m); return oc_decode_groups_end(&p, &m); }
    case OC_MSG_ALERTS_SUMMARY: { oc_alerts_summary m; memset(&m, 0, sizeof m); return oc_decode_alerts_summary(&p, &m); }
    case OC_MSG_MSG_RESTORED: { oc_broadcast m; memset(&m, 0, sizeof m); return oc_decode_broadcast(&p, &m); }
    case OC_MSG_SUMMARY: { oc_summary m; memset(&m, 0, sizeof m); return oc_decode_summary(&p, &m); }
    case OC_MSG_SUMMARY_QUEUED: { oc_summary_queued m; memset(&m, 0, sizeof m); return oc_decode_summary_queued(&p, &m); }
    case OC_MSG_SUMMARY_READY: { oc_summary_ready m; memset(&m, 0, sizeof m); return oc_decode_summary_ready(&p, &m); }
    case OC_MSG_SERVER_BUILD: { oc_server_build m; memset(&m, 0, sizeof m); return oc_decode_server_build(&p, &m); }
    case OC_MSG_PDM_OPENED: { oc_pdm_opened m; memset(&m, 0, sizeof m); return oc_decode_pdm_opened(&p, &m); }
    case OC_MSG_PDM_INVITE: { oc_pdm_invite m; memset(&m, 0, sizeof m); return oc_decode_pdm_invite(&p, &m); }
    case OC_MSG_PDM_HS_FOR: { oc_pdm_hs m; memset(&m, 0, sizeof m); return oc_decode_pdm_hs(&p, &m); }
    case OC_MSG_PDM_MSG: { oc_pdm_msg m; memset(&m, 0, sizeof m); return oc_decode_pdm_msg(&p, &m); }
    case OC_MSG_PDM_END: { oc_pdm_end m; memset(&m, 0, sizeof m); return oc_decode_pdm_end(&p, &m); }
    case OC_MSG_POLL: { oc_poll_msg m; memset(&m, 0, sizeof m); return oc_decode_poll(&p, &m); }
    case OC_MSG_COLLAPSED_UPDATED: { oc_set_collapsed m; memset(&m, 0, sizeof m); return oc_decode_set_collapsed(&p, &m); }
    case OC_MSG_WORKSPACE_SETTINGS: { oc_workspace_settings m; memset(&m, 0, sizeof m); return oc_decode_workspace_settings(&p, &m); }
    case OC_MSG_READ_RECEIPTS: { oc_read_receipts m; memset(&m, 0, sizeof m); return oc_decode_read_receipts(&p, &m); }
    case OC_MSG_MESSAGE_MOVED: { oc_message_moved m; memset(&m, 0, sizeof m); return oc_decode_message_moved(&p, &m); }
    case OC_MSG_FOUND_AT_TIME: { oc_found_at_time m; memset(&m, 0, sizeof m); return oc_decode_found_at_time(&p, &m); }
    case OC_MSG_EXPORT_INFO: { oc_export_info m; memset(&m, 0, sizeof m); return oc_decode_export_info(&p, &m); }
    case OC_MSG_EXPORT_CHUNK: { oc_export_chunk m; memset(&m, 0, sizeof m); return oc_decode_export_chunk(&p, &m); }
    case OC_MSG_EXPORT_END: { oc_export_end m; memset(&m, 0, sizeof m); return oc_decode_export_end(&p, &m); }
    case OC_MSG_PREVIEW_INFO: { oc_preview_info m; memset(&m, 0, sizeof m); return oc_decode_preview_info(&p, &m); }
    case OC_MSG_PREVIEW_CHUNK: { oc_preview_chunk m; memset(&m, 0, sizeof m); return oc_decode_preview_chunk(&p, &m); }
    case OC_MSG_PREVIEW_END: { oc_preview_end m; memset(&m, 0, sizeof m); return oc_decode_preview_end(&p, &m); }
    case OC_MSG_AGENT_TOKEN: { oc_agent_token m; memset(&m, 0, sizeof m); return oc_decode_agent_token(&p, &m); }
    case OC_MSG_CONNECTION_REQUEST: { oc_connection_request m; memset(&m, 0, sizeof m); return oc_decode_connection_request(&p, &m); }
    case OC_MSG_CONNECTION_DECIDED: { oc_connection_decided m; memset(&m, 0, sizeof m); return oc_decode_connection_decided(&p, &m); }
    case OC_MSG_OUTGOING_WEBHOOK_SECRET: { oc_outgoing_webhook_secret m; memset(&m, 0, sizeof m); return oc_decode_outgoing_webhook_secret(&p, &m); }
    case OC_MSG_RELEASE_NOTES: { oc_release_notes m; memset(&m, 0, sizeof m); return oc_decode_release_notes(&p, &m); }
    case OC_MSG_SYNC_DONE: { oc_sync m; memset(&m, 0, sizeof m); return oc_decode_sync(&p, &m); }
    case OC_MSG_TODO: { oc_todo_msg m; memset(&m, 0, sizeof m); return oc_decode_todo(&p, &m); }
    case OC_MSG_USER_UPDATED: { oc_user_updated m; memset(&m, 0, sizeof m); return oc_decode_user_updated(&p, &m); }
    case OC_MSG_INVITE_CREATED: { oc_invite_created m; memset(&m, 0, sizeof m); return oc_decode_invite_created(&p, &m); }
    case OC_MSG_PROFILE_UPDATED: { oc_profile_updated m; memset(&m, 0, sizeof m); return oc_decode_profile_updated(&p, &m); }
    case OC_MSG_INVITE_REVOKED: { oc_revoke_invite m; memset(&m, 0, sizeof m); return oc_decode_invite_revoked(&p, &m); }
    case OC_MSG_BACKFILL_DONE: { oc_backfill_done m; memset(&m, 0, sizeof m); return oc_decode_backfill_done(&p, &m); }
    case OC_MSG_ERROR: { oc_error m; memset(&m, 0, sizeof m); return oc_decode_error(&p, &m); }
    case OC_MSG_REACTIONS: { R(oc_reaction_entry e); return oc_decode_reactions(&p, e, OC_FUZZ_ROOM, &n16, &id); }
    case OC_MSG_CHANNEL_LIST: { R(oc_channel_list_entry e); return oc_decode_channel_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OC_MSG_WEBHOOK_LIST: { R(oc_webhook_list_entry e); return oc_decode_webhook_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OC_MSG_EMOJI_LIST: { R(oc_emoji_entry e); return oc_decode_emoji_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OC_MSG_SESSION_LIST: { R(oc_session_entry e); return oc_decode_session_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OC_MSG_FILE_CHANNELS: { R(oc_file_channel_entry e); return oc_decode_file_channels(&p, e, OC_FUZZ_ROOM, &n16); }
    case OC_MSG_NOTIFY_PREFS: { R(oc_notify_pref_entry e); return oc_decode_notify_prefs(&p, e, OC_FUZZ_ROOM, &n16, &b8); }
    case OC_MSG_CLIENT_SETTINGS: { static oc_client_settings m; R(oc_client_setting_entry e); return oc_decode_client_settings(&p, &m, e, OC_FUZZ_ROOM); }
    case OC_MSG_AUDIT_PAGE: { R(oc_audit_entry e); return oc_decode_audit_page(&p, e, OC_FUZZ_ROOM, &n16); }
    case OC_MSG_CALL_JOINED: { static oc_call_joined m; R(oc_call_part e); return oc_decode_call_joined(&p, &m, e, OC_FUZZ_ROOM); }
    case OC_MSG_CALL_ROSTER: { static oc_call_roster m; R(oc_call_part e); return oc_decode_call_roster(&p, &m, e, OC_FUZZ_ROOM); }
    case OC_MSG_CALL_STATE: { static oc_call_state m; R(uint64_t a); R(uint64_t b); return oc_decode_call_state(&p, &m, a, OC_FUZZ_ROOM, b, OC_FUZZ_ROOM); }
    case OC_MSG_CALL_HISTORY_PAGE: { static oc_call_history_page m; R(oc_call_hist_entry e); return oc_decode_call_history_page(&p, &m, e, OC_FUZZ_ROOM); }
    case OC_MSG_CALL_PAGE: {
        static oc_call_page m;
        static oc_call_stay stays[OC_CALL_PAGE_STAYS];
        static oc_call_invitee invitees[OC_CALL_PAGE_INVITEES];
        static oc_call_event events[OC_CALL_PAGE_EVENTS];
        static oc_call_recording recordings[OC_CALL_PAGE_RECORDINGS];
        static oc_call_tline lines[OC_CALL_PAGE_LINES];
        return oc_decode_call_page(&p, &m, stays, invitees, events, recordings, lines);
    }
    case OC_MSG_SCHEDULE: { static oc_schedule m; static oc_schedule_day d[OC_SCHEDULE_DAYS]; return oc_decode_schedule(&p, &m, d); }
    case OC_MSG_ALERT_PREFS: { static oc_slice terms[255]; static uint64_t people[255]; return oc_decode_alert_prefs(&p, terms, 255, &n8, people, 255, &b8b); }
    case OC_MSG_GROUP_INFO: { static oc_group_info m; R(uint64_t e); return oc_decode_group_info(&p, &m, e, OC_FUZZ_ROOM); }
    case OC_MSG_CHANNEL_GROUPS: { static oc_channel_groups m; R(uint64_t e); return oc_decode_channel_groups(&p, &m, e, OC_FUZZ_ROOM); }
    case OC_MSG_CHANNEL_VIA_GROUP: { static oc_channel_via_group m; R(uint64_t e); return oc_decode_channel_via_group(&p, &m, e, OC_FUZZ_ROOM); }
    case OC_MSG_ALERTS: { static oc_alerts m; R(oc_alert e); return oc_decode_alerts(&p, &m, e, OC_FUZZ_ROOM); }
    case OC_MSG_POLL_VOTERS: { R(oc_poll_voter e); return oc_decode_poll_voters(&p, e, OC_FUZZ_ROOM, &n16, &id); }
    case OC_MSG_USAGE: {
        static oc_usage m;
        static oc_usage_day days[OC_USAGE_MAX_DAYS];
        static oc_usage_week weeks[OC_USAGE_MAX_WEEKS];
        static oc_usage_channel channels[OC_USAGE_TOP_CHANNELS];
        return oc_decode_usage(&p, &m, days, weeks, channels);
    }
    case OC_MSG_MUTED_USERS: { static uint64_t ids[OC_MAX_MUTED_USERS]; return oc_decode_muted_users(&p, ids, &n16); }
    case OC_MSG_BLOCKS: { static uint64_t ids[OC_MAX_BLOCKS]; return oc_decode_blocks(&p, &b8, ids, &n16); }
    case OC_MSG_BLOCK_LIST: { static oc_block_entry e[OC_BLOCK_LIST_MAX]; return oc_decode_block_list(&p, e, &n16); }
    case OC_MSG_PROFILE_FIELDS: { static oc_profile_field e[OC_MAX_PROFILE_FIELDS]; return oc_decode_profile_fields(&p, e, &n8); }
    case OC_MSG_AGENT_TOKEN_LIST: { R(oc_agent_token_entry e); return oc_decode_agent_token_list(&p, &id, e, OC_FUZZ_ROOM, &n16); }
    case OC_MSG_CONNECTION_LIST: { R(oc_connection_entry e); return oc_decode_connection_list(&p, &b8, e, OC_FUZZ_ROOM, &n16); }
    case OC_MSG_OUTGOING_WEBHOOK_LIST: { R(oc_outgoing_webhook_entry e); return oc_decode_outgoing_webhook_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OC_MSG_USER_LIST: { R(oc_user_list_entry e); return oc_decode_user_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OC_MSG_INVITE_LIST: { R(oc_invite_entry e); return oc_decode_invite_list(&p, e, OC_FUZZ_ROOM, &n16); }
    case OC_MSG_SEARCH_RESULTS: { R(oc_search_result_entry e); return oc_decode_search_results(&p, e, OC_FUZZ_ROOM, &n16, &b8); }
    default:
        return OC_FUZZ_NOT_SENT;
    }
}
#undef R
