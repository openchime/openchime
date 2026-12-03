/* Reactions: the quick-reaction slots, who reacted, and whether a reaction is
 * one's own. */

#include "ocg/reactions.h"
#include "ocg/draw.h"
#include "ocg/menu.h"
#include "ocg/ui.h"

/* A muted person's reactions (SET_USER_MUTE): each row folded to "Reaction from a
 * muted person" with its own Show, revealed one at a time and remembered for
 * as long as the client runs. The Show buttons drawn this frame. */
typedef struct { uint64_t mid, uid; char emoji[40]; } rx_shown;

static char  g_quick_names[OCG_REACTIONS_QUICK_NAMES_CAP] = OCG_QUICK_DEFAULT;

static ocg_rxn_chip g_rxn_chip[24];

static int g_n_rxn_chip;

static rx_shown g_rx_shown[64];

static int g_n_rx_shown;

static ocg_rx_show_hits g_rx_show_hits[16];

static int g_n_rx_show_hits;

static ocg_chips g_chips[OCG_REACTIONS_CHIPS_MAX];

static int g_n_chips;

void ocg_reactions_quick_rebuild(void) {
    ocg_menu_n_quick_set(0);
    const char *p = g_quick_names;
    while (*p && ocg_menu_n_quick() < 6) {
        char name[40]; size_t n = 0;
        while (*p == ' ' || *p == ',') p++;
        while (*p && *p != ',' && n + 1 < sizeof name) name[n++] = *p++;
        name[n] = '\0';
        while (n && name[n - 1] == ' ') name[--n] = '\0';
        if (!n) continue;
        const char *e = oca_emoji_by_name(name);
        if (e) { ocg_menu_react_emo()[ocg_menu_n_quick()] = e; ocg_menu_n_quick_set(ocg_menu_n_quick() + 1); }
    }
    if (ocg_menu_n_quick() == 0) {          /* never leave the menu with no reactions */
        snprintf(g_quick_names, sizeof g_quick_names, "%s", OCG_QUICK_DEFAULT);
        const char *d[6] = { "+1", "heart", "joy", "tada", "eyes", "cry" };
        for (int i = 0; i < 6; i++) { ocg_menu_react_emo()[ocg_menu_n_quick()] = oca_emoji_by_name(d[i]); ocg_menu_n_quick_set(ocg_menu_n_quick() + 1); }
    }
}

void ocg_reactions_quick_slot_get(int slot, char *out, size_t cap) {
    out[0] = '\0';
    const char *p = g_quick_names;
    for (int i = 0; i < slot && p; i++) { p = strchr(p, ','); if (p) p++; }
    if (!p) return;
    while (*p == ' ') p++;
    size_t n = 0;
    while (*p && *p != ',' && n + 1 < cap) out[n++] = *p++;
    out[n] = '\0';
    while (n && out[n - 1] == ' ') out[--n] = '\0';
}

int ocg_reactions_quick_slots_filled(void) {
    int n = 0;
    for (int i = 0; i < OCG_QUICK_SLOTS; i++) {
        char nm[40]; ocg_reactions_quick_slot_get(i, nm, sizeof nm);
        if (nm[0] && oca_emoji_by_name(nm)) n++;
    }
    return n;
}

void ocg_reactions_quick_slot_set(int slot, const char *name) {
    if (slot < 0 || slot >= OCG_QUICK_SLOTS) return;
    char s[OCG_QUICK_SLOTS][40];
    for (int i = 0; i < OCG_QUICK_SLOTS; i++) ocg_reactions_quick_slot_get(i, s[i], sizeof s[i]);
    if (name[0])
        for (int i = 0; i < OCG_QUICK_SLOTS; i++)
            if (i != slot && !strcmp(s[i], name)) memcpy(s[i], s[slot], sizeof s[i]);   /* i != slot: two rows */
    snprintf(s[slot], sizeof s[slot], "%s", name);
    char out[sizeof g_quick_names]; out[0] = '\0';
    for (int i = 0; i < OCG_QUICK_SLOTS; i++)
        snprintf(out + strlen(out), sizeof out - strlen(out), "%s%s", i ? "," : "", s[i]);
    snprintf(g_quick_names, sizeof g_quick_names, "%s", out);
    ocg_reactions_quick_rebuild();
}

const char *ocg_reactions_quick_name_for(const char *glyph) {
    size_t n = 0;
    const oca_emoji *all = oca_emoji_all(&n);
    for (size_t i = 0; i < n; i++)
        if (!strcmp(all[i].emoji, glyph)) return all[i].name;
    for (size_t i = 0; i < n; i++) {
        if (!all[i].tonable) continue;
        for (uint8_t t = 0; t < OCA_SKIN_COUNT; t++) {
            char buf[32];
            if (oca_emoji_with_tone(&all[i], t, buf, sizeof buf) && !strcmp(buf, glyph))
                return all[i].name;
        }
    }
    return NULL;
}

int ocg_reactions_reaction_is_mine(const oca_msg *msg, const char *emoji) {
    for (int i = 0; i < msg->n_reactions; i++)
        if (msg->reactions[i].mine && strcmp(msg->reactions[i].emoji, emoji) == 0) return 1;
    return 0;
}

static int rx_revealed(uint64_t mid, uint64_t uid, const char *emoji) {
    for (int i = 0; i < g_n_rx_shown; i++)
        if (g_rx_shown[i].mid == mid && g_rx_shown[i].uid == uid && !strcmp(g_rx_shown[i].emoji, emoji)) return 1;
    return 0;
}

void ocg_reactions_rx_reveal(int hit) {
    if (hit < 0 || hit >= g_n_rx_show_hits) return;
    int k = g_n_rx_shown < (int)(sizeof g_rx_shown / sizeof g_rx_shown[0]) ? g_n_rx_shown++
                                                                          : (int)(sizeof g_rx_shown / sizeof g_rx_shown[0]) - 1;
    g_rx_shown[k].mid = g_rx_show_hits[hit].mid;
    g_rx_shown[k].uid = g_rx_show_hits[hit].uid;
    snprintf(g_rx_shown[k].emoji, sizeof g_rx_shown[k].emoji, "%s", g_rx_show_hits[hit].emoji);
}

void ocg_reactions_draw_reactors_list(ocg_gfx *rt, const oca_model *m, ocg_rectf reg) {
    g_n_rxn_chip = 0;
    g_n_rx_show_hits = 0;
    /* The chips are the message's, as the client knows it now: the list below
     * is a snapshot the daemon sent, which a reaction made since -- this
     * client's own included -- does not update, while the message's own
     * reactions follow every reaction event. The people come from the list. */
    const oca_msg *rmsg = ocg_ui_find_msg(oca_model_channel((oca_model *)m, ocg_ui_msg_channel_of(m->reactlist_message)),
                                  m->reactlist_message);
    if (m->n_reactors == 0 && !(rmsg && rmsg->n_reactions)) {
        ocg_draw_text(rt, "No reactions.", ocg_draw_meta(),
                  ocg_draw_rf(reg.left + 16, reg.top + 8, reg.right - 12, reg.top + 30), OCG_COL_FAINT);
        return;
    }
    float y = reg.top + 6;
    {
        /* Distinct emoji, in the order they first appear, with how many reacted
         * and whether you are one of them. */
        float cx = reg.left + 14, ch = 24, top = y;
        size_t nsrc = rmsg ? (size_t)rmsg->n_reactions : m->n_reactors;
        for (size_t i = 0; i < nsrc; i++) {
            const char *e = rmsg ? rmsg->reactions[i].emoji : m->reactors[i].emoji;
            int seen = 0;
            for (int k = 0; k < g_n_rxn_chip; k++) if (!strcmp(g_rxn_chip[k].emoji, e)) seen = 1;
            if (seen || g_n_rxn_chip >= (int)(sizeof g_rxn_chip / sizeof g_rxn_chip[0])) continue;
            int count = 0, mine = 0;
            if (rmsg) {
                count = (int)rmsg->reactions[i].count;
                mine = ocg_reactions_reaction_is_mine(rmsg, e);
            } else {
                /* A muted person's reactions are no part of the count, as the
                 * daemon leaves them out of the message's own chips (SET_USER_MUTE). */
                for (size_t j = 0; j < m->n_reactors; j++)
                    if (!strcmp(m->reactors[j].emoji, e) && !oca_model_is_muted_user(m, m->reactors[j].user_id)) {
                        count++;
                        if (m->reactors[j].user_id == m->user_id) mine = 1;
                    }
            }
            if (count <= 0) continue;
            char cnt[16];
            snprintf(cnt, sizeof cnt, "%d", count);
            float cw = 34 + ocg_draw_text_width(cnt, ocg_draw_meta());
            if (cx + cw > reg.right - 12) { cx = reg.left + 14; top += ch + 5; }
            ocg_rectf ocg_draw_chip = ocg_draw_rf(cx, top, cx + cw, top + ch);
            ocg_draw_fill_round(rt, ocg_draw_chip, OCG_R_CONTROL, mine ? OCG_COL_SELECT : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, ocg_draw_chip, OCG_R_CONTROL, mine ? OCG_COL_ACCENT : OCG_COL_BORDER, 1.0f);
            ocg_draw_emoji_fmt(rt, e, ocg_draw_rf(cx + 4, top, cx + 22, top + ch), ocg_draw_emoji_s());
            ocg_draw_text(rt, cnt, ocg_draw_meta(), ocg_draw_rf(cx + 24, top, ocg_draw_chip.right - 4, top + ch),
                      mine ? OCG_COL_TEXT : OCG_COL_MUTED);
            /* The transcript's hit-box array, so the toggle -- and which way it
             * goes -- is decided in one place (on_click). */
            if (g_n_chips < (int)(sizeof g_chips / sizeof g_chips[0])) {
                g_chips[g_n_chips].r = ocg_draw_chip;
                g_chips[g_n_chips].mid = m->reactlist_message;
                g_chips[g_n_chips].mine = (uint8_t)mine;
                snprintf(g_chips[g_n_chips].emoji, sizeof g_chips[g_n_chips].emoji, "%s", e);
                g_n_chips++;
            }
            g_rxn_chip[g_n_rxn_chip].r = ocg_draw_chip;
            g_rxn_chip[g_n_rxn_chip].count = count;
            g_rxn_chip[g_n_rxn_chip].mine = (uint8_t)mine;
            snprintf(g_rxn_chip[g_n_rxn_chip].emoji, sizeof g_rxn_chip[0].emoji, "%s", e);
            g_n_rxn_chip++;
            cx += cw + 5;
        }
        y = top + ch + 10;
    }
    for (size_t i = 0; i < m->n_reactors && y < reg.bottom; i++) {
        const oca_reactor_row *rr = &m->reactors[i];
        ocg_draw_emoji_fmt(rt, rr->emoji, ocg_draw_rf(reg.left + 14, y, reg.left + 38, y + OCG_ROW_H), ocg_draw_emoji_s());
        /* A person this reader muted: folded, as their messages are, until
         * this one reaction is shown (SET_USER_MUTE). */
        int folded = oca_model_is_muted_user(m, rr->user_id) &&
                     !rx_revealed(m->reactlist_message, rr->user_id, rr->emoji);
        const char *nm = folded ? "Reaction from a muted person" : oca_model_user_name(m, rr->user_id);
        float right = reg.right - 12;
        if (folded) {
            const char *sl = "Show";
            float bw = ocg_draw_text_width(sl, ocg_draw_meta()) + 16;
            ocg_rectf b = ocg_draw_rf(reg.right - 12 - bw, y + 4, reg.right - 12, y + OCG_ROW_H - 4);
            int hot = ocg_draw_in_rect(b, ocg_draw_mouse_x(), ocg_draw_mouse_y());
            ocg_draw_fill_round(rt, b, OCG_R_CONTROL, hot ? OCG_COL_HOVER : OCG_COL_INPUT);
            ocg_draw_stroke_round(rt, b, OCG_R_CONTROL, OCG_COL_BORDER, 1.0f);
            int oa = ocg_draw_meta()->align;
            ocg_draw_meta()->align = ST_ALIGN_CENTER;
            ocg_draw_text(rt, sl, ocg_draw_meta(), b, OCG_COL_TEXT);
            ocg_draw_meta()->align = oa;
            if (g_n_rx_show_hits < (int)(sizeof g_rx_show_hits / sizeof g_rx_show_hits[0])) {
                g_rx_show_hits[g_n_rx_show_hits].r = b;
                g_rx_show_hits[g_n_rx_show_hits].mid = m->reactlist_message;
                g_rx_show_hits[g_n_rx_show_hits].uid = rr->user_id;
                snprintf(g_rx_show_hits[g_n_rx_show_hits].emoji, sizeof g_rx_show_hits[0].emoji, "%s", rr->emoji);
                g_n_rx_show_hits++;
            }
            right = b.left - 8;
        }
        ocg_draw_text(rt, (nm && nm[0]) ? nm : "user", ocg_draw_ui(),
                  ocg_draw_rf(reg.left + 44, y, right, y + OCG_ROW_H), folded ? OCG_COL_FAINT : OCG_COL_TEXT);
        y += OCG_ROW_H;
    }
}

/* This component's state, as the other components reach it. */
char *ocg_reactions_quick_names(void) { return g_quick_names; }
const ocg_rxn_chip *ocg_reactions_rxn_chip(void) { return g_rxn_chip; }
int ocg_reactions_n_rxn_chip(void) { return g_n_rxn_chip; }
const ocg_rx_show_hits *ocg_reactions_rx_show_hits(void) { return g_rx_show_hits; }
int ocg_reactions_n_rx_show_hits(void) { return g_n_rx_show_hits; }
ocg_chips *ocg_reactions_chips(void) { return g_chips; }
int  ocg_reactions_n_chips(void) { return g_n_chips; }
void ocg_reactions_n_chips_set(int n) { g_n_chips = n; }
