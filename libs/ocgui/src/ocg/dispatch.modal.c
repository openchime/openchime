/* Dispatch: the modal frame's dispatch -- which dialog is open, its card, keys,
 * clicks, entering and finishing it, and the confirm dialog's action. */

#include "ocg/apps.h"
#include "ocg/appviews.h"
#include "ocg/help.h"
#include "ocg/dispatch.h"
#include "ocg/dispatch.priv.h"
#include "ocg/about.h"
#include "ocg/chprops.h"
#include "ocg/activity.h"
#include "ocg/admin.h"
#include "ocg/bars.h"
#include "ocg/calls.h"
#include "ocg/composer.h"
#include "ocg/crash.h"
#include "ocg/dms.h"
#include "ocg/draw.h"
#include "ocg/tidy.h"
#include "ocg/versions.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/files.h"
#include "ocg/header.h"
#include "ocg/history.h"
#include "ocg/jumpcal.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/messagemenu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/notify.h"
#include "ocg/palette.h"
#include "ocg/prefs.h"
#include "ocg/reactions.h"
#include "ocg/search.h"
#include "ocg/shortcuts.h"
#include "ocg/sidebar.h"
#include "ocg/status.h"
#include "ocg/summary.h"
#include "ocg/thread.h"
#include "ocg/feedback.h"
#include "ocg/toasts.h"
#include "ocg/transcript.h"
#include "ocg/ui.h"
#include "ocg/voice.h"
#include "ocg/workspaces.h"
#include "ocg/wsmgr.h"

/* The form's photo column: the avatar as everyone sees it, and the two actions on
 * it. ocg_draw_user_avatar fetches a photo it does not have yet, and the frame repaints
 * on every tick — including inside the form's nested loop — so an upload that
 * lands while the card is open replaces the initial in place. */
#define FORM_SIDE_W   OCG_UIS(168.0f)

#define FORM_SIDE_GAP OCG_UIS(24.0f)

static const ocg_modal_spec *modal_current(void);

static uint64_t g_confirm_root;     /* OCG_CONF_DRAFT_DELETE: the draft's thread root */

void ocg_dispatch_confirm_run(ocg_window *hwnd) {
    (void)hwnd;
    switch (ocg_modal_confirm_act()) {
    case OCG_CONF_WEBHOOK_DELETE: oca_client_delete_webhook(ocg_ui_client(), ocg_modal_confirm_id()); break;
    case OCG_CONF_CALL_START: ocg_calls_call_start_confirmed(hwnd, ocg_modal_confirm_id()); break;
    case OCG_CONF_FOLDER_DELETE: ocg_files_folder_delete(ocg_modal_confirm_id()); break;
    case OCG_CONF_CALL_TRANSCRIBE: {
        const oca_model *cm = ocg_ui_call_client() ? oca_client_model(ocg_ui_call_client()) : NULL;
        if (cm && cm->in_call && cm->call.call_id == ocg_modal_confirm_id() && cm->call.tr_on)
            oca_client_call_transcribe(ocg_ui_call_client(), ocg_modal_confirm_id(), OCW_TRANSCRIBE_ALLOW);
        break;
    }
    case OCG_CONF_CALL_END: {
        const oca_model *cm = ocg_ui_model();
        if (cm && ocg_ui_call_here(cm) && cm->call.call_id == ocg_modal_confirm_id()) oca_client_call_end(ocg_ui_client(), ocg_modal_confirm_id());
        break;
    }
    case OCG_CONF_WEBHOOK_ROTATE: oca_client_rotate_webhook(ocg_ui_client(), ocg_modal_confirm_id());
                              ocg_sidebar_await_webhook_set(1); break;
    case OCG_CONF_INVITE_REVOKE:  oca_client_revoke_invite(ocg_ui_client(), ocg_modal_confirm_id()); break;
    case OCG_CONF_DEACTIVATE_SELF: oca_client_deactivate_self(ocg_ui_client()); break;
    case OCG_CONF_MARK_ALL: {     /* asked, and answered: as Mark all read does at once */
        int n = (int)ocg_modal_confirm_id();
        oca_client_mark_all_read(ocg_ui_client());
        char msg[64];
        snprintf(msg, sizeof msg, "Marked %d conversation%s read.", n, n == 1 ? "" : "s");
        ocg_feedback_confirm(msg);
        break; }
    case OCG_CONF_LEAVE_MANY:     ocg_sidebar_bulk_leave(); break;
    case OCG_CONF_EMOJI_DELETE:   oca_client_delete_emoji(ocg_ui_client(), ocg_admin_confirm_emoji()); break;
    case OCG_CONF_MESSAGE_MOVE:   ocg_palette_move_send(ocg_modal_confirm_id(), ocg_palette_move_to()); break;
    case OCG_CONF_SNIPPET_PASTE: {         /* REQ-226: the paste, as a snippet */
        char *t = ocg_composer_snip_paste(); ocg_composer_snip_paste_set(NULL);
        ocg_composer_snippet_compose(ocg_bars_main(), t);
        free(t);
        break; }
    case OCG_CONF_TIDY: ocg_tidy_open(hwnd); break;
    case OCG_CONF_PFIELD_DELETE:
        oca_client_set_profile_field(ocg_ui_client(), ocg_modal_confirm_id(), OCW_PROFILE_FIELD_DELETE, 0, 0, "", "");
        break;
    case OCG_CONF_AGENT_REMOVE:
        oca_client_remove_agent(ocg_ui_client(), ocg_modal_confirm_id());
        if (ocg_admin_agt_sel() == ocg_modal_confirm_id()) ocg_admin_agt_sel_set(0);
        break;
    case OCG_CONF_AGENT_REVOKE: oca_client_revoke_agent_token(ocg_ui_client(), ocg_admin_agt_sel(), ocg_modal_confirm_id()); break;
    case OCG_CONF_CONN_REVOKE: oca_client_revoke_connection(ocg_ui_client(), ocg_modal_confirm_id(), 0); break;
    case OCG_CONF_CONN_REVOKE_ALL: oca_client_revoke_connection(ocg_ui_client(), ocg_modal_confirm_id(), 1); break;
    case OCG_CONF_OUTWH_DELETE: oca_client_delete_outgoing_webhook(ocg_ui_client(), ocg_modal_confirm_id()); break;
    case OCG_CONF_APP_UNINSTALL:  ocg_apps_confirmed(OCG_CONF_APP_UNINSTALL, ocg_modal_confirm_id()); break;
    case OCG_CONF_APP_KEY_REMOVE: ocg_apps_confirmed(OCG_CONF_APP_KEY_REMOVE, ocg_modal_confirm_id()); break;
    case OCG_CONF_APP_LINK_END:   ocg_apps_confirmed(OCG_CONF_APP_LINK_END, ocg_modal_confirm_id()); break;
    case OCG_CONF_APP_GRANT_END:  oca_client_app_grant_revoke(ocg_ui_client(), ocg_modal_confirm_id()); break;
    case OCG_CONF_LINKIFIER_DELETE: oca_client_set_linkifier(ocg_ui_client(), ocg_modal_confirm_id(), 1, 0, NULL, NULL); break;
    case OCG_CONF_CERT_TRUST: ocg_workspaces_cert_trust_run(ocg_bars_main()); break;
    case OCG_CONF_PDM_TRUST:  oca_client_pdm_trust(ocg_ui_client(), ocg_modal_confirm_id()); break;
    case OCG_CONF_PDM_SAFETY: break;   /* shown, nothing to do */
    case OCG_CONF_VERSIONS: break;
    case OCG_CONF_LINK_OPEN: {
        char u[OCG_TRANSCRIPT_CONFIRM_URL_CAP];
        memcpy(u, ocg_transcript_confirm_url(), sizeof u);
        ocg_transcript_link_open(u);
        break;
    }
    case OCG_CONF_BROADCAST: { /* a send's text, now confirmed (REQ-221, ocg_composer_bc_gate) */
        ocg_bc_held h = (*ocg_composer_bc_conf());
        memset(ocg_composer_bc_conf(), 0, sizeof (*ocg_composer_bc_conf()));
        ocg_composer_bc_confirmed_set(1);
        ocg_composer_bc_resume(ocg_composer_bc_conf_path(), h);
        ocg_composer_bc_confirmed_set(0);
        break;
    }
    case OCG_CONF_GROUP_DELETE:
        oca_client_delete_group(ocg_ui_client(), ocg_modal_confirm_id());
        if (ocg_composer_grp_sel() == ocg_modal_confirm_id()) ocg_composer_grp_sel_set(0);
        break;
    case OCG_CONF_APP_ACTION: ocg_appviews_confirmed(); break;
    case OCG_CONF_CHANNEL_GROUP_REMOVE:
        oca_client_channel_group(ocg_ui_client(), ocg_admin_confirm_cid(), ocg_modal_confirm_id(), 0);
        break;
    case OCG_CONF_MENTION_ADD:
        for (int i = 0; i < ocg_messagemenu_n_mention_add(); i++)
            oca_client_channel_invite(ocg_ui_client(), ocg_messagemenu_mention_cid(), ocg_messagemenu_mention_add()[i]);
        break;
    /* "" is what the original call passed and what the daemon expects for a toggle;
     * "1" would have been a plausible-looking change of behaviour smuggled in with
     * a refactor. */
    case OCG_CONF_WS_FORGET: ocg_workspaces_ws_forget_begin(ocg_wsmgr_confirm_ws()); break;
    case OCG_CONF_WS_FORGET_ALL: ocg_workspaces_ws_forget_all(); break;
    case OCG_CONF_WS_FORGET_SET: ocg_workspaces_ws_forget_set(); break;
    case OCG_CONF_DRAFT_DELETE: ocg_dispatch_draft_delete(ocg_modal_confirm_id(), g_confirm_root); break;
    case OCG_CONF_CHANNEL_ARCHIVE: oca_client_update_channel(ocg_ui_client(), ocg_modal_confirm_id(),
                                                        OCW_CHUP_ARCHIVE, ""); break;
    case OCG_CONF_CHANNEL_PRIVATE: oca_client_update_channel(ocg_ui_client(), ocg_modal_confirm_id(),
                                                        OCW_CHUP_PRIVATE, ""); break;
    case OCG_CONF_CHANNEL_PUBLIC:  oca_client_update_channel(ocg_ui_client(), ocg_modal_confirm_id(),
                                                        OCW_CHUP_PUBLIC, ""); break;
    default: break;
    }
    ocg_modal_confirm_act_set(OCG_CONF_NONE); ocg_modal_confirm_id_set(0);
}

static void draw_confirm(ocg_gfx *rt, ocg_rectf body) {
    if (ocg_modal_confirm_act() == OCG_CONF_CERT_TRUST) { ocg_workspaces_cert_q_body(rt, body); return; }
    if (ocg_modal_confirm_act() == OCG_CONF_VERSIONS) { ocg_versions_draw(rt, body); return; }
    /* Wrapping text, because a confirmation that clips its own explanation is worse
     * than one that does not explain. */
    ocg_draw_text(rt, ocg_modal_confirm_body(), ocg_draw_meta_w(),
              ocg_draw_rf(body.left + 4, body.top + 8, body.right - 4, body.bottom - 4), OCG_COL_TEXT);
}

void ocg_dispatch_draw_modal(ocg_gfx *rt, const oca_model *m, float W, float H) {
    if (!ocg_ui_modal_open()) {
        ocg_modal_card_set(ocg_draw_rf(0, 0, 0, 0));
        ocg_modal_n_modal_btns_set(0);
        ocg_modal_close_btn_set(ocg_draw_rf(0, 0, 0, 0));
        return;
    }
    const ocg_modal_spec *s = modal_current();
    ocg_rectf body = ocg_modal_frame(rt, s, W, H);

    /* CLIP the body to itself. The bodies that scroll already clip (ocg_draw_ovl_begin);
     * the ones that do not — the form, the notification prologue — drew straight
     * past the card at large text, over the shell behind it and over the footer
     * buttons. Clipping turns an unreadable overlap into an obvious truncation,
     * and the card growing with the text removes most of the truncation
     *. The clip lives here rather than in ocg_modal_frame because the frame
     * returns and the caller draws afterwards. */
    /* NEVER an inverted rect. At a large scale in a small window the scaled title
     * band and footer can exceed the card, leaving body.bottom above body.top —
     * and D2D faulted INSIDE d2d1.dll on an inverted clip rather than refusing it.
     * That crash took the client down mid-suite and surfaced as a dozen unrelated
     * failures. */
    ocg_rectf clip = ocg_draw_rf(body.left, body.top,
                          body.right > body.left ? body.right : body.left,
                          body.bottom > body.top ? body.bottom : body.top);
    ocg_gfx_clip_push(rt, ocg_draw_gr(clip));
    if (ocg_ui_prefs_open())       ocg_prefs_draw_prefs(rt, body);
    else if (ocg_ui_keys_open())   ocg_shortcuts_draw_keys(rt, body);
    else if (ocg_ui_about_open())  ocg_about_draw_about_app(rt, body);
    else if (ocg_ui_wsmgr_open())  ocg_wsmgr_draw_wsmgr(rt, body);
    else if (ocg_ui_notify_open()) ocg_prefs_draw_notify_prefs(rt, m, body);
    else if (ocg_ui_confirm_open()) draw_confirm(rt, body);
    else if (ocg_ui_sessions_open()) ocg_admin_draw_sessions(rt, m, body);
    else if (ocg_ui_status_open()) ocg_status_draw_status_body(rt, body);
    else if (ocg_ui_sch_open())    ocg_composer_draw_sched_custom(rt, body);
    else if (ocg_ui_sr_open())     ocg_summary_draw_sumrange(rt, body);
    else if (ocg_ui_jc_open())     ocg_jumpcal_draw_jumpcal(rt, body);
    else if (ocg_ui_cpick_open())  ocg_calls_draw_newcall(rt, m, body);
    else if (ocg_ui_pj_open())     ocg_calls_draw_prejoin(rt, m, body);
    else if (ocg_ui_wsu_open())    ocg_workspaces_draw_wsunused(rt, body);
    else if (ocg_ui_pc_open())     ocg_composer_draw_poll_compose(rt, body);
    else if (ocg_ui_te_open())     ocg_composer_draw_table_editor(rt, body);
    else if (ocg_ui_sv_open())     ocg_transcript_draw_snippet_view(rt, body);
    else if (ocg_ui_chprops_open()) ocg_chprops_draw(rt, m, body);
    else if (ocg_ui_src_open())    ocg_transcript_draw_source_view(rt, body);
    else if (ocg_ui_form_open() && ocg_modal_form_side()->on) {
        /* Two columns: the fields get everything left of the photo column. The
         * column is drawn first, though an open select list is bounded by the
         * ocg_field rect it is given and cannot reach it. */
        float split = body.right - FORM_SIDE_W - FORM_SIDE_GAP;
        ocg_modal_draw_form_side(rt, m, ocg_draw_rf(split + FORM_SIDE_GAP, body.top, body.right, body.bottom));
        ocg_modal_draw_form(rt, ocg_draw_rf(body.left, body.top, split, body.bottom));
    }
    else if (ocg_ui_form_open())   ocg_modal_draw_form(rt, body);
    ocg_gfx_clip_pop(rt);
}

static const ocg_modal_spec *modal_current(void) {
    static ocg_modal_spec sp;
    memset(&sp, 0, sizeof sp);
    ocg_modal_off_cmd_set(OCG_MODAL_NO_OFF);
    if (ocg_ui_te_open()) {
        /* Insert / Save is a COMMAND, as Post poll is: it checks first, and a
         * refusal keeps the card open with the reason under the grid. */
        sp.title = ocg_composer_te_mode() ? "Edit table" : "Insert table";
        sp.size = OCG_MODAL_LG;
        sp.want_h = (OCG_MODAL_TITLE_H + ocg_composer_te_body_h() + OCG_MODAL_FOOT_H + OCG_UIS(16.0f)) / ocg_ui_text_scale();
        sp.buttons[0] = (ocg_mbtn){ "Cancel", OCG_MB_NORMAL, OCG_MODAL_CANCEL };
        sp.buttons[1] = (ocg_mbtn){ ocg_composer_te_mode() ? "Save" : "Insert", OCG_MB_PRIMARY, 93 };
        sp.n_buttons = 2;
    } else if (ocg_ui_pc_open()) {
        /* Post poll / Save are COMMANDS, as Schedule is: they check first, and
         * a refusal keeps the card open with the reason at its field. Close
         * poll now is the danger button, on the far left, and only while the
         * poll is open to close. */
        const oca_poll_view *pp = ocg_composer_pc_poll();
        int nb = 0;
        sp.title = ocg_composer_pc_mode() ? "Edit poll" : "Create a poll";
        sp.size = OCG_MODAL_LG;
        sp.want_h = (OCG_MODAL_TITLE_H + ocg_composer_poll_compose_body_h() + OCG_MODAL_FOOT_H + OCG_UIS(16.0f)) / ocg_ui_text_scale();
        if (pp && !ocg_msgtext_poll_closed(pp)) sp.buttons[nb++] = (ocg_mbtn){ "Close poll now", OCG_MB_DANGER, 92 };
        sp.buttons[nb++] = (ocg_mbtn){ "Cancel", OCG_MB_NORMAL, OCG_MODAL_CANCEL };
        sp.buttons[nb++] = (ocg_mbtn){ ocg_composer_pc_mode() ? "Save" : "Post poll", OCG_MB_PRIMARY, 91 };
        sp.n_buttons = nb;
    } else if (ocg_ui_sr_open()) {
        /* Summarize is a COMMAND, as Schedule is, and grey until both days are
         * picked: there is nothing to summarize before that. */
        uint64_t rs, re;
        sp.title = "Summarize custom date range";
        sp.size = OCG_MODAL_LG;
        sp.want_h = (OCG_MODAL_TITLE_H + ocg_summary_sumrange_body_h() + OCG_MODAL_FOOT_H + OCG_UIS(16.0f)) / ocg_ui_text_scale();
        sp.buttons[0] = (ocg_mbtn){ "Cancel",    OCG_MB_NORMAL,  OCG_MODAL_CANCEL };
        sp.buttons[1] = (ocg_mbtn){ "Summarize", OCG_MB_PRIMARY, 310 };
        if (oca_sumcal_range(ocg_summary_sr_cal(), &rs, &re) != 0) ocg_modal_off_cmd_set(310);
        sp.n_buttons = 2;
    } else if (ocg_ui_wsu_open()) {
        sp.title = "Remove unused workspaces";
        sp.size = OCG_MODAL_SM;
        sp.buttons[0] = (ocg_mbtn){ "Cancel",   OCG_MB_NORMAL,  OCG_MODAL_CANCEL };
        sp.buttons[1] = (ocg_mbtn){ "Continue", OCG_MB_PRIMARY, OCG_WSM_CMD_UNUSED_GO };
        sp.n_buttons = 2;
    } else if (ocg_ui_pj_open()) {
        /* The pre-join screen: Join, which also says a recording was seen. */
        static char pjt[OCW_CALL_SUBJECT_MAX + 16];
        const oca_call_view *pv = ocg_ui_model() ? oca_model_call(ocg_ui_model(), ocg_calls_pj_id()) : NULL;
        snprintf(pjt, sizeof pjt, "Join %s", pv && pv->subject[0] ? pv->subject : "the call");
        sp.title = pjt;
        sp.size = OCG_MODAL_LG;
        sp.buttons[0] = (ocg_mbtn){ "Cancel", OCG_MB_NORMAL, OCG_MODAL_CANCEL };
        sp.buttons[1] = (ocg_mbtn){ "Join", OCG_MB_PRIMARY, OCG_CC_REC_JOIN };
        sp.n_buttons = 2;
    } else if (ocg_ui_cpick_open()) {
        /* New Call (CALLS.md §2): Start -- Invite in a call -- grey until
         * someone is asked, and while more are asked than the call holds. */
        const oca_model *nm = ocg_ui_model();
        sp.title = ocg_calls_cpick_invite() ? "Invite to the call" : "New call";
        sp.size = OCG_MODAL_LG;
        sp.buttons[0] = (ocg_mbtn){ "Cancel", OCG_MB_NORMAL, OCG_MODAL_CANCEL };
        sp.buttons[1] = (ocg_mbtn){ ocg_calls_cpick_invite() ? "Invite" : "Start the call", OCG_MB_PRIMARY, OCG_CC_PICK_GO };
        if (!nm || !ocg_calls_newcall_ticked() || ocg_calls_newcall_ticked() > ocg_calls_newcall_room(nm)) ocg_modal_off_cmd_set(OCG_CC_PICK_GO);
        sp.n_buttons = 2;
    } else if (ocg_ui_jc_open()) {
        /* Jump is a COMMAND, as Summarize is, and grey until a day is picked. */
        sp.title = ocg_jumpcal_jc_parent() ? "Jump to date in this thread" : "Jump to date";
        sp.size = OCG_MODAL_SM;
        sp.want_h = (OCG_MODAL_TITLE_H + ocg_jumpcal_body_h() + OCG_MODAL_FOOT_H + OCG_UIS(16.0f)) / ocg_ui_text_scale();
        sp.buttons[0] = (ocg_mbtn){ "Cancel", OCG_MB_NORMAL,  OCG_MODAL_CANCEL };
        sp.buttons[1] = (ocg_mbtn){ "Jump",   OCG_MB_PRIMARY, 311 };
        if (!ocg_jumpcal_jc_d()) ocg_modal_off_cmd_set(311);
        sp.n_buttons = 2;
    } else if (ocg_ui_sch_open()) {
        /* Schedule is a COMMAND, not OCG_MODAL_OK: it validates first, and a time
         * that has passed keeps the card open with the reason, which a plain OK
         * (close, then commit) cannot do. Enter reaches it the same way. */
        sp.title = ocg_ui_sch_insert() ? "Insert a time" : "Schedule message";
        sp.size = OCG_MODAL_SM;
        sp.want_h = (OCG_MODAL_TITLE_H + ocg_composer_sched_custom_body_h() + OCG_MODAL_FOOT_H + OCG_UIS(16.0f)) / ocg_ui_text_scale();
        sp.buttons[0] = (ocg_mbtn){ "Cancel",   OCG_MB_NORMAL,  OCG_MODAL_CANCEL };
        sp.buttons[1] = ocg_ui_sch_insert() ? (ocg_mbtn){ "Insert", OCG_MB_PRIMARY, 305 }
                                     : (ocg_mbtn){ "Schedule", OCG_MB_PRIMARY, 304 };
        sp.n_buttons = 2;
    } else if (ocg_ui_status_open()) {
        sp.title = "Set a status";
        sp.size = OCG_MODAL_SM;
        sp.want_h = ocg_status_want_h();
        /* "Clear status" lives HERE now, not on the profile popover — but only
         * when there is a status to clear (cmd 52 clears and closes), placed
         * FIRST so the frame's layout keeps Save on the outside. */
        sp.n_buttons = 0;
        {
            const oca_model *cm = ocg_ui_model();
            if (cm) for (size_t i = 0; i < cm->n_users; i++)
                if (cm->users[i].user_id == cm->user_id) {
                    if (cm->users[i].status_text[0] || cm->users[i].status_emoji[0])
                        sp.buttons[sp.n_buttons++] = (ocg_mbtn){ "Clear status", OCG_MB_NORMAL, 52 };
                    break;
                }
        }
        sp.buttons[sp.n_buttons++] = (ocg_mbtn){ "Cancel", OCG_MB_NORMAL,  OCG_MODAL_CANCEL };
        sp.buttons[sp.n_buttons++] = (ocg_mbtn){ "Save",   OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.commit = ocg_status_commit;
    } else if (ocg_ui_form_open()) {
        /* A form is the one modal whose height depends on its content, so the
         * height is MEASURED from its rows — the field-count heuristic gave a
         * three-ocg_field card 300px whatever the rows added up to, and the status
         * form's chips clipped at the bottom edge. Width is the small class
         * unless the form carries the photo column, which takes the large one
         * and measures its rows at the narrower ocg_field width they get. */
        sp.title = ocg_modal_form_title();
        sp.size = ocg_modal_form_side()->on ? OCG_MODAL_LG : OCG_MODAL_SM;
        {
            float bw = OCG_UIS(ocg_modal_form_side()->on ? 720.0f : 460.0f) - 2 * OCG_MODAL_PAD;
            if (ocg_modal_form_side()->on) bw -= FORM_SIDE_W + FORM_SIDE_GAP;
            float rows = 4;
            int has_select = 0;
            for (int i = 0; i < ocg_modal_form_n(); i++) {
                rows += ocg_modal_form_rowh(&ocg_modal_form_f()[i], bw);
                if (ocg_modal_form_f()[i].kind == OCG_FF_SELECT) has_select = 1;
            }
            /* A select's list opens INSIDE the card and shows as many rows as fit,
             * so a card measured only to its closed fields gave a one-ocg_field time
             * picker a two-row list. Reserve the list's full height below the
             * fields whenever there is a select to open. */
            if (has_select) rows += OCG_FORM_SEL_VISIBLE * OCG_UIS(26.0f) + OCG_UIS(12.0f);
            if (ocg_modal_form_side()->on && rows < ocg_modal_form_side_h()) rows = ocg_modal_form_side_h();
            /* want_h is in unscaled DIPs (ocg_modal_frame applies OCG_UIS); the sums
             * above are already scaled, so divide the scale back out. */
            sp.want_h = (OCG_MODAL_TITLE_H + rows + OCG_MODAL_FOOT_H + OCG_UIS(16.0f)) / ocg_ui_text_scale();
        }
        sp.buttons[0] = (ocg_mbtn){ "Cancel", OCG_MB_NORMAL,  OCG_MODAL_CANCEL };
        sp.buttons[1] = (ocg_mbtn){ "OK",     OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 2;
    } else if (ocg_ui_confirm_open()) {
        /* OCG_MODAL_SM with a danger primary: the one shape every destructive
         * confirmation shares, so none of them has to invent it. */
        sp.title = ocg_modal_confirm_title();
        sp.size = OCG_MODAL_SM;
        sp.buttons[0] = (ocg_mbtn){ "Cancel",     OCG_MB_NORMAL,         OCG_MODAL_CANCEL };
        sp.buttons[1] = (ocg_mbtn){ ocg_modal_confirm_ok(), OCG_MB_DANGER_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 2;
        if (ocg_modal_confirm_act() == OCG_CONF_WS_FORGET_SET) sp.size = OCG_MODAL_LG;   /* it names every one */
        if (ocg_modal_confirm_act() == OCG_CONF_VERSIONS) sp.size = OCG_MODAL_LG;
        if (ocg_modal_confirm_act() == OCG_CONF_PDM_SAFETY || ocg_modal_confirm_act() == OCG_CONF_VERSIONS) {
            sp.buttons[0] = (ocg_mbtn){ "Done", OCG_MB_PRIMARY, OCG_MODAL_OK };
            sp.n_buttons = 1;
        } else if (ocg_modal_confirm_act() == OCG_CONF_TIDY) {
            sp.buttons[0] = (ocg_mbtn){ "Later", OCG_MB_NORMAL, OCG_MODAL_CANCEL };
            sp.buttons[1] = (ocg_mbtn){ ocg_modal_confirm_ok(), OCG_MB_PRIMARY, OCG_MODAL_OK };
        } else if (ocg_modal_confirm_act() == OCG_CONF_PDM_TRUST) {
            sp.buttons[1] = (ocg_mbtn){ ocg_modal_confirm_ok(), OCG_MB_PRIMARY, OCG_MODAL_OK };
        } else if (ocg_modal_confirm_act() == OCG_CONF_CALL_TRANSCRIBE) {
            /* Not allowing is no less an answer than allowing. */
            sp.buttons[0] = (ocg_mbtn){ "Don't", OCG_MB_NORMAL, OCG_MODAL_CANCEL };
            sp.buttons[1] = (ocg_mbtn){ ocg_modal_confirm_ok(), OCG_MB_PRIMARY, OCG_MODAL_OK };
        }
        if (ocg_modal_confirm_act() == OCG_CONF_CERT_TRUST) {
            /* The safe answer is the primary, on the right, and Enter's; trusting
             * is the danger button, alone on the far left (ask_trust_cert). */
            sp.size = OCG_MODAL_LG;
            int n = 0;
            sp.buttons[n++] = (ocg_mbtn){ "Trust and connect", OCG_MB_DANGER, OCG_MODAL_OK };
            sp.buttons[n++] = (ocg_mbtn){ "Copy fingerprint",  OCG_MB_NORMAL, OCG_CERT_CMD_COPY };
            /* Offered where there is a viewer to open: elsewhere the button did nothing. */
            if (ocg_workspaces_trust()->der_len && OCG_PLAT_CERT_VIEWER)
                sp.buttons[n++] = (ocg_mbtn){ "View certificate", OCG_MB_NORMAL, OCG_CERT_CMD_VIEW };
            sp.buttons[n++] = (ocg_mbtn){ "Don't connect",     OCG_MB_PRIMARY, OCG_MODAL_CANCEL };
            sp.n_buttons = n;
            /* Measured as the body is drawn, at the width the card will have;
             * want_h is in unscaled DIPs. */
            float bw = OCG_UIS(720.0f) - 2 * OCG_MODAL_PAD;
            sp.want_h = (OCG_MODAL_TITLE_H + ocg_workspaces_cert_q_body(NULL, ocg_draw_rf(0, 0, bw, 0)) + OCG_MODAL_FOOT_H + OCG_UIS(24.0f))
                        / ocg_ui_text_scale();
        }
    } else if (ocg_ui_prefs_open()) {
        sp.title = "Preferences";
        sp.subtitle = "Saved to your account, so they follow you to another machine.";
        sp.size = OCG_MODAL_LG;
        sp.buttons[0] = (ocg_mbtn){ "Cancel", OCG_MB_NORMAL,  OCG_MODAL_CANCEL };
        sp.buttons[1] = (ocg_mbtn){ "Save",   OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 2;
        sp.snapshot = ocg_prefs_snapshot; sp.restore = ocg_prefs_restore; sp.commit = ocg_prefs_save;
    } else if (ocg_ui_notify_open()) {
        sp.title = "Notifications";
        sp.subtitle = "Per conversation, plus keywords, priority people and your schedule.";
        sp.size = OCG_MODAL_LG;
        /* ONE button, as Slack's notification preferences have. Every control
         * here applies the moment it is clicked — the level chips always did,
         * and the keyword, priority and schedule editors reach the server the
         * same way — so a Cancel could only ever have undone the two settings it
         * knew how to compensate for, while silently keeping the other three.
         * A promise the card cannot keep is worse than no promise. */
        sp.buttons[0] = (ocg_mbtn){ "Done", OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 1;
        sp.snapshot = NULL; sp.restore = NULL; sp.commit = NULL;
    } else if (ocg_ui_sessions_open()) {
        sp.title = "Active sessions";
        sp.subtitle = "Where you are signed in. Sign out everywhere revokes all of them.";
        sp.size = OCG_MODAL_LG;
        sp.buttons[0] = (ocg_mbtn){ "Done", OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 1;
    } else if (ocg_ui_about_open() && ocg_about_article() >= 0 && (size_t)ocg_about_article() < ocg_help_n) {
        /* A help article: its title, its text, the way back to the others. */
        sp.title = ocg_help_articles[ocg_about_article()].title;
        sp.size = OCG_MODAL_LG;
        sp.buttons[0] = (ocg_mbtn){ "All articles", OCG_MB_NORMAL, OCG_HELP_CMD_LIST };
        sp.buttons[1] = (ocg_mbtn){ "Close", OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 2;
    } else if (ocg_ui_about_open() && ocg_about_whatsnew()) {
        sp.title = "What's new";
        sp.size = OCG_MODAL_LG;
        sp.buttons[0] = (ocg_mbtn){ "Open on openchime.io", OCG_MB_NORMAL, OCG_WN_CMD_OPEN };
        sp.buttons[1] = (ocg_mbtn){ "Close", OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 2;
    } else if (ocg_ui_chprops_open() && !ocg_ui_form_open() && !ocg_ui_confirm_open()) {
        /* Channel properties: its id in the footer to copy, and Close. */
        sp.title = ocg_chprops_title();
        sp.subtitle = ocg_chprops_subtitle();
        sp.size = OCG_MODAL_LG;
        sp.buttons[0] = (ocg_mbtn){ "Copy channel ID", OCG_MB_NORMAL,  OCG_CHP_CMD_COPY };
        sp.buttons[1] = (ocg_mbtn){ "Close",           OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 2;
    } else if (ocg_ui_sv_open()) {
        /* A snippet (REQ-226): its title, the whole text, copy and save. */
        static char sub[64];
        const oca_msg *on = NULL;
        sp.title = ocg_transcript_sv_title();
        snprintf(sub, sizeof sub, "%s%s", oct_lex_label(ocg_transcript_sv_lang()), ocg_transcript_sv_edited() ? " (edited)" : "");
        sp.subtitle = sub;
        sp.size = OCG_MODAL_LG;
        sp.buttons[0] = (ocg_mbtn){ "Copy",     OCG_MB_NORMAL,  OCG_SV_CMD_COPY };
        sp.buttons[1] = (ocg_mbtn){ "Download", OCG_MB_NORMAL,  OCG_SV_CMD_SAVE };
        sp.buttons[2] = (ocg_mbtn){ "Close",    OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 3;
        if (ocg_transcript_sv_mid() && ocg_msgtext_snip_find(ocg_transcript_sv_mid(), ocg_transcript_sv_aid(), &on) &&
            ocg_ui_msg_may_edit(ocg_ui_model(), on))
            sp.buttons[sp.n_buttons++] = (ocg_mbtn){ "Edit", OCG_MB_NORMAL, OCG_SV_CMD_EDIT };
    } else if (ocg_ui_src_open()) {
        sp.title = "Message source";
        sp.subtitle = "Exactly as it was written, before formatting.";
        sp.size = OCG_MODAL_LG;
        sp.buttons[0] = (ocg_mbtn){ "Copy",  OCG_MB_NORMAL,  OCG_SRC_CMD_COPY };
        sp.buttons[1] = (ocg_mbtn){ "Close", OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 2;
    } else if (ocg_ui_about_open()) {
        sp.title = "About OpenChime";
        sp.size = OCG_MODAL_SM;
        sp.want_h = (OCG_MODAL_TITLE_H + OCG_ABOUT_ROWS * OCG_UIS(32.0f) + OCG_UIS(16.0f) + OCG_MODAL_FOOT_H + OCG_UIS(16.0f))
                    / ocg_ui_text_scale();
        sp.buttons[0] = (ocg_mbtn){ "Copy",  OCG_MB_NORMAL,  OCG_ABOUT_CMD_COPY };
        sp.buttons[1] = (ocg_mbtn){ "What's new", OCG_MB_NORMAL, OCG_ABOUT_CMD_WHATSNEW };
        sp.buttons[2] = (ocg_mbtn){ "Close", OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 3;
    } else if (ocg_ui_keys_open()) {
        sp.title = "Keyboard shortcuts";
        sp.size = OCG_MODAL_LG;
        sp.buttons[0] = (ocg_mbtn){ "Close", OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 1;
    } else {   /* ocg_ui_wsmgr_open() */
        sp.title = "Workspaces";
        sp.subtitle = "Sign out keeps a workspace here; Remove deletes it from this device.";
        sp.size = OCG_MODAL_LG;
        sp.buttons[0] = (ocg_mbtn){ "Done", OCG_MB_PRIMARY, OCG_MODAL_OK };
        sp.n_buttons = 1;
        if (ocg_workspaces_n_sw() > 0) {   /* danger: the frame puts it on the left, away from Done */
            sp.buttons[sp.n_buttons++] = (ocg_mbtn){ "Remove all", OCG_MB_DANGER, OCG_WSM_CMD_REMOVE_ALL };
            sp.buttons[sp.n_buttons++] = (ocg_mbtn){ "Remove unused\xE2\x80\xA6", OCG_MB_NORMAL, OCG_WSM_CMD_UNUSED };
            /* While it checks: Remove N, the ones picked, grey while none is. */
            static char rm[40];
            int np = ocg_workspaces_wsp_n_picked();
            if (ocg_workspaces_wsp_on()) {
                snprintf(rm, sizeof rm, "Remove %d", np);
                sp.buttons[sp.n_buttons++] = (ocg_mbtn){ rm, OCG_MB_NORMAL, OCG_WSM_CMD_UNREACH_GO };
                if (!np) ocg_modal_off_cmd_set(OCG_WSM_CMD_UNREACH_GO);
            } else sp.buttons[sp.n_buttons++] = (ocg_mbtn){ "Remove unreachable", OCG_MB_NORMAL, OCG_WSM_CMD_UNREACH };
        }
    }
    return &sp;
}

void ocg_dispatch_main_modal_enter(ocg_window *hwnd, int *flag) {
    /* A CONFIRMATION must not move you: it is a question about what you are looking
     * at, and answering "Revoke" in Admin > Invites dumped you on Home, losing the
     * list you were working in. The your-account modals below do set OCG_VIEW_HOME,
     * because they are not about the current view at all. */
    /* Scheduling is about the conversation you are in, so it keeps you there too. */
    /* And the sign-in card keeps its place under ANY dialog. The attempt a dialog
     * starts from it -- a reset code, an invitation -- is watched only while the
     * card is the view (ocg_workspaces_signin_poll), so moving to Home on the way in left OK
     * with an attempt nobody watched: no browser, an empty Home, and a client
     * still waiting on the browser. */
    int keep_view = (flag == ocg_ui_confirm_open_ref()) || (flag == ocg_ui_sch_open_ref()) || (flag == ocg_ui_sr_open_ref()) ||
                    (flag == ocg_ui_jc_open_ref()) || (flag == ocg_ui_pc_open_ref()) || (flag == ocg_ui_wsu_open_ref()) ||
                    (flag == ocg_ui_cpick_open_ref()) || (flag == ocg_ui_pj_open_ref()) ||
                    /* A snippet's or a file's whole text is about what it was
                     * opened from: View raw in the Files view leaves you there. */
                    (flag == ocg_ui_sv_open_ref()) ||
                    ocg_ui_view() == OCG_VIEW_SIGNIN ||
                    /* A form opened from Admin -- renaming an emoji, a group's
                     * details -- is about the list it was opened from, and
                     * leaves you on it, as a confirmation there does. */
                    ocg_ui_view() == OCG_VIEW_ADMIN ||
                    /* And a to-do's, from To-do (REQ-231): about that list. */
                    ocg_ui_view() == OCG_VIEW_LATER ||
                    /* And a folder's, from Files (REQ-143): about the files there. */
                    ocg_ui_view() == OCG_VIEW_FILES;
    int prev_view = ocg_ui_view();
    /* A modal covers the window; it is not about the profile beside it. Edit
     * profile is opened FROM your own card, and saving it should leave that card
     * showing -- updated -- not close it underneath you. */
    uint64_t kept_profile = ocg_ui_rp_mode() == OCG_RP_PROFILE ? ocg_ui_profile_uid() : 0;
    /* The dialog this one is being opened from, if it is one that can be resumed
     * (ocg_composer_modal_stack()). Read before ocg_ui_close_overlays() clears it. */
    int *opener = ocg_ui_prefs_open() ? ocg_ui_prefs_open_ref() : ocg_ui_keys_open() ? ocg_ui_keys_open_ref() :
                  ocg_ui_wsmgr_open() ? ocg_ui_wsmgr_open_ref() : ocg_ui_notify_open() ? ocg_ui_notify_open_ref() :
                  ocg_ui_sessions_open() ? ocg_ui_sessions_open_ref() :
                  ocg_ui_pc_open() ? ocg_ui_pc_open_ref() : ocg_ui_chprops_open() ? ocg_ui_chprops_open_ref() : NULL;
    if (opener == flag) opener = NULL;
    /* The poll card asks the broadcast confirmation over itself (ocg_composer_bc_gate) and
     * comes back under it: put away here, since ocg_dispatch_main_close_overlays() leaves it. */
    if (opener == ocg_ui_pc_open_ref()) { ocg_ui_pc_open_set(0); ocg_composer_pc_fields_hide(); }
    /* Channel properties too: a form or a confirm opened from it is drawn in its
     * place, and it comes back when that one closes (chprops.h). */
    if (opener == ocg_ui_chprops_open_ref()) { ocg_ui_chprops_open_set(0); ocg_chprops_closed(); }
    ocg_dispatch_modal_entering = 1;
    /* The jump calendar opened over a thread is about that thread: it stays. */
    ocg_dispatch_modal_keep_thread = (flag == ocg_ui_jc_open_ref()) && ocg_jumpcal_jc_parent();
    ocg_ui_close_overlays();
    ocg_dispatch_modal_keep_thread = 0;
    ocg_dispatch_modal_entering = 0;
    if (opener && ocg_composer_n_modal_stack() < OCG_COMPOSER_MODAL_STACK_MAX)
        { ocg_composer_modal_stack()[ocg_composer_n_modal_stack()] = opener; ocg_composer_n_modal_stack_set(ocg_composer_n_modal_stack() + 1); }
    if (kept_profile) { ocg_ui_profile_uid_set(kept_profile); ocg_ui_rp_push(OCG_RP_PROFILE); }
    /* The transient overlays too, and this was a real bug rather than tidiness:
     * the command palette and the emoji picker each claim EVERY click while open
     * (on_click returns early for them), and ocg_ui_layout_natives hides their boxes
     * whenever something covers the window — so a palette left open behind a modal
     * was INVISIBLE and ate every click meant for the card. A user reaches it by
     * opening Preferences with the palette up. ocg_ui_close_overlays() cannot do this
     * itself: it has no window handle, and these three need one to restore focus
     * and repaint. */
    if (ocg_ui_pal_open())  ocg_ui_palette_close(hwnd);
    if (ocg_ui_pick_open()) ocg_ui_picker_close(hwnd);
    ocg_ui_menu_set(OCG_MENU_NONE); ocg_menu_hover_set(-1);
    ocg_menu_submenu_close();
    ocg_ui_more_open_set(0);
    *flag = 1;
    ocg_ui_view_set(keep_view ? prev_view : OCG_VIEW_HOME);
    /* The card's own ocg_field is native, so it is hidden under the dialog here, as
     * ocg_ui_modal_finish puts it back. */
    if (ocg_ui_view() == OCG_VIEW_SIGNIN) ocg_ui_layout_signin(ocg_bars_main());
    const ocg_modal_spec *s = modal_current();
    if (s->snapshot) s->snapshot();
    /* Repaint NOW, so the frame's geometry exists before any click can arrive:
     * the card rect is measured during paint, and the guard in ocg_dispatch_modal_frame_click
     * swallows clicks until it exists — correct, but it meant the first click after
     * opening was silently lost. This was main at first, which is
     * NULL whenever our window is not in the foreground, so the invalidate did
     * nothing in exactly the case that needed it. Take the window as an argument
     * and there is nothing to be wrong about. */
    if (hwnd) { ocg_ui_invalidate(); ocg_ui_paint_now(); }
}

void ocg_dispatch_main_modal_finish(int save) {
    /* The broadcast confirmation said no to (ocg_composer_bc_unconfirmed), once the card
     * it may have been asked over is back. */
    int bc_no = !save && ocg_ui_confirm_open() && ocg_modal_confirm_act() == OCG_CONF_BROADCAST;
    ocg_ui_tp_open_set(0);   /* nothing floating may outlive the card it was opened from */
    if (ocg_ui_pick_open() && ocg_emoji_picker_floats()) ocg_ui_picker_close(NULL);
    if (ocg_field_status_edit()) ocg_field_show(ocg_field_status_edit(), 0);
    for (int k = 0; k < 2; k++) if (ocg_field_sr_edit()[k]) ocg_field_show(ocg_field_sr_edit()[k], 0);
    if (ocg_jumpcal_jc_edit()) ocg_field_show(ocg_jumpcal_jc_edit(), 0);
    if (ocg_field_wsm_q()) ocg_field_show(ocg_field_wsm_q(), 0);
    if (ocg_field_wsu_edit()) ocg_field_show(ocg_field_wsu_edit(), 0);
    ocg_composer_pc_fields_hide();
    int te_was = ocg_ui_te_open();
    const ocg_modal_spec *s = modal_current();
    /* A confirmation's "commit" is its action. Handled here rather than through
     * spec->commit so the action can take the window handle. */
    if (ocg_ui_form_open()) { ocg_modal_form_collect(save); ocg_ui_form_open_set(0); }
    if (save && ocg_ui_confirm_open()) { ocg_ui_confirm_open_set(0); ocg_ui_confirmed(ocg_bars_main()); }
    /* Later, ✕, Esc or the scrim: the prompt sleeps for a month. */
    if (!save && ocg_ui_confirm_open() && ocg_modal_confirm_act() == OCG_CONF_TIDY) ocg_tidy_later();
    /* A long paste not made a snippet is pasted as it would have been (REQ-226). */
    if (!save && ocg_ui_confirm_open() && ocg_modal_confirm_act() == OCG_CONF_SNIPPET_PASTE && ocg_composer_snip_paste()) {
        char *t = ocg_composer_snip_paste(); ocg_composer_snip_paste_set(NULL);
        ocg_composer_ed_paste_text(t);
        free(t);
    }
    if (save) { if (s->commit) s->commit(); }
    else      { if (s->restore) s->restore(); }
    ocg_ui_prefs_open_set(0); ocg_ui_keys_open_set(0); ocg_ui_about_open_set(0); ocg_ui_wsmgr_open_set(0); ocg_ui_notify_open_set(0);
    ocg_ui_confirm_open_set(0); ocg_ui_sessions_open_set(0); ocg_ui_status_open_set(0); ocg_ui_sch_open_set(0); ocg_ui_sr_open_set(0); ocg_ui_pc_open_set(0);
    ocg_ui_jc_open_set(0);
    if (ocg_ui_cpick_open()) { ocg_ui_cpick_open_set(0); ocg_calls_newcall_closed(); }
    if (ocg_ui_pj_open()) { ocg_ui_pj_open_set(0); ocg_calls_prejoin_closed(); }
    ocg_ui_wsu_open_set(0);
    ocg_ui_te_open_set(0);
    ocg_ui_sv_open_set(0);
    if (ocg_ui_chprops_open()) { ocg_ui_chprops_open_set(0); ocg_chprops_closed(); }
    if (ocg_ui_src_open()) { ocg_ui_src_open_set(0); free(ocg_transcript_src_text()); ocg_transcript_src_text_set(NULL); }
    if (te_was) ocg_composer_te_closed();
    if (ocg_ui_view() == OCG_VIEW_SIGNIN) ocg_ui_layout_signin(ocg_bars_main());   /* its fields, back */
    /* Back to the dialog this one was opened from (ocg_composer_modal_stack()). Its snapshot
     * is the one taken when IT opened and is left alone: the dialog on top was a
     * detour, not a second opening. The action above may have left instead --
     * removing the workspace you are in signs you out -- and then the stack is
     * already empty. */
    if (ocg_composer_n_modal_stack() > 0) {
        ocg_composer_n_modal_stack_set(ocg_composer_n_modal_stack() - 1);
        int *back = ocg_composer_modal_stack()[ocg_composer_n_modal_stack()];
        *back = 1;
        if (back == ocg_ui_wsmgr_open_ref()) {
            ocg_workspaces_sw_book_load();
            if (ocg_field_wsm_q()) { ocg_field_show(ocg_field_wsm_q(), 1); ocg_field_focus_set(ocg_field_wsm_q()); }
        }
    }
    if (bc_no) ocg_composer_bc_unconfirmed();
}

int ocg_dispatch_modal_frame_click(ocg_window *hwnd, int x, int y) {
    (void)hwnd;
    if (!ocg_ui_modal_open()) return 0;
    /* Nothing is dismissible until the frame has been PAINTED once: the card rect
     * is measured during paint, and an unset one made every click "outside", so a
     * modal opened from a menu or a keystroke and clicked before the next repaint
     * dismissed itself. */
    if (ocg_modal_card().right <= ocg_modal_card().left) return 1;
    if (ocg_draw_in_rect(ocg_modal_close_btn(), x, y)) { ocg_ui_modal_finish(0); return 1; }
    for (int i = 0; i < ocg_modal_n_modal_btns(); i++)
        if (ocg_draw_in_rect(ocg_modal_btns()[i].r, x, y)) {
            int cmd = ocg_modal_btns()[i].cmd;
            if (cmd == OCG_MODAL_OK)          { ocg_ui_modal_finish(1); }
            else if (cmd == OCG_MODAL_CANCEL) { ocg_ui_modal_finish(0); }
            else                          ocg_ui_command(hwnd, cmd);
            return 1;
        }
    /* Outside the card dismisses, and dismiss means CANCEL — the same as ✕ and
     * Esc. A click in the dark that silently saved would be the worst of the
     * three. */
    if (!ocg_draw_in_rect(ocg_modal_card(), x, y)) { ocg_ui_modal_finish(0); return 1; }
    return 0;
}

int ocg_dispatch_modal_key(ocg_window *hwnd, int vk) {
    (void)hwnd;
    if (!ocg_ui_modal_open()) return 0;
    /* A dropdown floating over the modal owns Escape first — closing the card
     * underneath it and leaving the list open is the wrong half, and the
     * pre-translate handler that would have caught this returns early while a
     * modal is up (deliberately: shortcuts must not open surfaces behind it). */
    if (vk == OCG_KEY_ESCAPE && ocg_ui_tp_open()) { ocg_ui_tp_open_set(0); return 1; }
    /* And for a form's open OCG_FF_SELECT list: Escape closes the list, not the card
     * it is standing on. */
    if (vk == OCG_KEY_ESCAPE && ocg_modal_form_sel_field() >= 0) { ocg_modal_form_sel_field_set(-1); return 1; }
    if (ocg_modal_form_sel_field() < 0 && ocg_modal_form_focus_key(hwnd, vk)) return 1;
    /* Same rule for an emoji picker floating over the card. */
    if (vk == OCG_KEY_ESCAPE && ocg_ui_pick_open() && ocg_emoji_picker_floats()) {
        ocg_ui_picker_close(hwnd);
        return 1;
    }
    if (vk == OCG_KEY_ESCAPE) { ocg_ui_modal_finish(0); return 1; }
    /* View source scrolls from the keyboard as well as with the wheel. */
    if (ocg_ui_src_open() && (vk == OCG_KEY_UP || vk == OCG_KEY_DOWN || vk == OCG_KEY_PRIOR || vk == OCG_KEY_NEXT ||
                       vk == OCG_KEY_HOME || vk == OCG_KEY_END)) {
        float page = ocg_modal_card().bottom - ocg_modal_card().top - OCG_MODAL_TITLE_H - OCG_MODAL_FOOT_H;
        if (page < OCG_LINE_H) page = OCG_LINE_H;
        if (vk == OCG_KEY_UP)    ocg_draw_ovl_scroll_set(ocg_draw_ovl_scroll() - OCG_LINE_H);
        if (vk == OCG_KEY_DOWN)  ocg_draw_ovl_scroll_set(ocg_draw_ovl_scroll() + OCG_LINE_H);
        if (vk == OCG_KEY_PRIOR) ocg_draw_ovl_scroll_set(ocg_draw_ovl_scroll() - page);
        if (vk == OCG_KEY_NEXT)  ocg_draw_ovl_scroll_set(ocg_draw_ovl_scroll() + page);
        if (vk == OCG_KEY_HOME)  ocg_draw_ovl_scroll_set(0);
        if (vk == OCG_KEY_END)   ocg_draw_ovl_scroll_set(ocg_draw_ovl_max());
        if (ocg_draw_ovl_scroll() < 0) ocg_draw_ovl_scroll_set(0);
        if (ocg_draw_ovl_scroll() > ocg_draw_ovl_max()) ocg_draw_ovl_scroll_set(ocg_draw_ovl_max());
        ocg_ui_invalidate();
        return 1;
    }
    if (vk == OCG_KEY_RETURN) {
        if (ocg_modal_primary_cmd() == OCG_MODAL_OK) ocg_ui_modal_finish(1);
        else if (ocg_modal_primary_cmd() == OCG_MODAL_CANCEL) { ocg_ui_modal_finish(0); }
        else if (ocg_modal_primary_cmd() != -1)  ocg_ui_command(hwnd, ocg_modal_primary_cmd());
        return 1;
    }
    return 0;
}

void ocg_dispatch_main_layout_natives(ocg_window *hwnd) {
    {   /* The fields are placed against the same columns the scene draws, so
         * they need the same scale -- computed here too, because layout can
         * run before a paint. */
        ocg_irect rc0; ocg_ui_client_rect(hwnd, &rc0);
        ocg_ui_shell_scale_update(OCG_DIPF(rc0.right), OCG_DIPF(rc0.bottom));
    }
    ocg_composer_layout_composer(hwnd);     /* also does ocg_ui_layout_find */
    ocg_search_layout_search(hwnd);
    ocg_emoji_layout_emoji_find(hwnd);

    int covered = ocg_ui_window_is_covered();
    /* The palette is itself the cover, so it does not consult `covered`. */
    if (ocg_field_pal_edit()) ocg_field_show(ocg_field_pal_edit(), ocg_ui_pal_open());
    /* The form's fields are part of the modal, so they do not consult `covered`
     * either -- the modal IS what covers the window -- but they DO consult the
     * open OCG_FF_SELECT list, which is drawn over them. This is the predicate
     * CLIENT.md requires every field's visibility to be decided by, and a new
     * one has to name itself here too. */
    int sel_list_open = ocg_ui_form_open() && ocg_modal_form_sel_field() >= 0;
    for (int i = 0; i < OCG_FORM_MAX_FIELDS; i++) {
        if (!ocg_field_form_edit()[i]) continue;
        ocg_rectf b = ocg_modal_form_erect()[i];
        ocg_field_show(ocg_field_form_edit()[i], !sel_list_open && ocg_ui_form_open() && b.right > b.left);
    }
    /* Over a modal only when a modal owns the picker -- the one companion
     * allowed to float above a card (the time-picker rule). */
    if (ocg_field_pick_edit()) ocg_field_show(ocg_field_pick_edit(), ocg_ui_pick_open() && (!covered || ocg_emoji_picker_floats()));
    /* The range card's fields, as the status field: the card owns them. */
    for (int k = 0; k < 2; k++)
        if (ocg_field_sr_edit()[k]) ocg_field_show(ocg_field_sr_edit()[k], ocg_ui_sr_open() && ocg_summary_sr_erect()[k].right > ocg_summary_sr_erect()[k].left);
    if (ocg_jumpcal_jc_edit()) ocg_field_show(ocg_jumpcal_jc_edit(), ocg_ui_jc_open() && ocg_jumpcal_jc_erect().right > ocg_jumpcal_jc_erect().left);
    if (ocg_field_wsm_q()) ocg_field_show(ocg_field_wsm_q(), ocg_ui_wsmgr_open() && ocg_wsmgr_wsm_qbox().right > ocg_wsmgr_wsm_qbox().left);
    if (ocg_field_wsu_edit()) ocg_field_show(ocg_field_wsu_edit(), ocg_ui_wsu_open() && ocg_workspaces_wsu_erect().right > ocg_workspaces_wsu_erect().left);
    /* The poll composer's: a row past the last is hidden, as is a row that
     * cannot change once the poll has votes (it takes no keyboard then). */
    if (ocg_field_pc_q()) ocg_field_show(ocg_field_pc_q(), ocg_ui_pc_open() && ocg_composer_pc_qrect().right > ocg_composer_pc_qrect().left);
    if (ocg_field_pc_time()) ocg_field_show(ocg_field_pc_time(), ocg_ui_pc_open() && ocg_composer_pc_trect().right > ocg_composer_pc_trect().left);
    for (int i = 0; i < OCW_POLL_MAX_OPTIONS; i++)
        if (ocg_field_pc_opt()[i]) ocg_field_show(ocg_field_pc_opt()[i], ocg_ui_pc_open() && i < ocg_composer_pc_n() && ocg_composer_pc_orect()[i].right > ocg_composer_pc_orect()[i].left);
    if (ocg_field_status_edit()) ocg_field_show(ocg_field_status_edit(), ocg_ui_status_open() && ocg_status_erect().right > ocg_status_erect().left);
    /* The table editor's one ocg_field is live for as long as the editor is: it is
     * where the keys go, wherever the cell it is in has been scrolled to (a
     * cell not drawn leaves it no rect to take a click in). */
    ocg_field_show(ocg_field_te_field(), ocg_ui_te_open());
}
