/* The transcript: the message list, scrolling, selection, links and hit
 * testing in it. */
#ifndef OCG_TRANSCRIPT_H
#define OCG_TRANSCRIPT_H

#include "ocg/ui.h"
#include "ocg/activity.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/field.h"
#include "ocg/history.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"

uint64_t   ocg_transcript_sv_aid(void);
int        ocg_transcript_sv_is_file(void);   /* the viewer shows a file (View raw), not a snippet */
/* View raw: the snippet viewer on a shared text file, plain, under its name. */
#define OCG_TRANSCRIPT_VIEW_RAW_MAX (5u * 1024u * 1024u)
void ocg_transcript_file_view_open(ocg_window *hwnd, const oca_attachment *at);
/* Whether a file can be viewed so: text, JSON or XML, still stored, 5 MiB or less. */
int  ocg_transcript_file_viewable(const char *mime, uint64_t size, int reclaimed);
char      *ocg_transcript_sv_title(void);
char      *ocg_transcript_sv_file(void);
int        ocg_transcript_sv_lang(void);
uint64_t   ocg_transcript_sv_mid(void);       /* the message it is on, 0 for a file */
int        ocg_transcript_sv_edited(void);
char *ocg_transcript_src_text(void);
void  ocg_transcript_src_text_set(char *text);
ocg_rectf ocg_transcript_src_rect(void);
#define OCG_TRANSCRIPT_CONFIRM_URL_CAP 1024
char *ocg_transcript_confirm_url(void);        /* OCG_TRANSCRIPT_CONFIRM_URL_CAP bytes */

/* Open the viewer on message `mid`'s snippet (REQ-226): its text, lexed once, whole. */
void ocg_transcript_snippet_view_open(ocg_window *hwnd, const oca_attachment *at, uint64_t mid);
/* The viewer's body: every line, numbered, scrolled with the wheel. */
void ocg_transcript_draw_snippet_view(ocg_gfx *rt, ocg_rectf body);
/* View source: the message's body exactly as stored, before any formatting,
 * spoilers included as written. The decrypted body for an end-to-end message,
 * since that is the one the client holds and renders. */
void ocg_transcript_source_view_open(ocg_window *hwnd, const char *body);
/* Its body: the text wrapped in the code face, scrolled with the wheel and the
 * keys (ocg_dispatch_modal_key). Drawn as text, not in a field: a ocg_field holds OCG_FIELD_BUF and a
 * body may be OCW_MAX_BODY_SIZE. */
void ocg_transcript_draw_source_view(ocg_gfx *rt, ocg_rectf body);
/* Press option `idx` of poll `mid` (REQ-225): one choice moves to it, or is
 * taken back if it was already there; several choices toggle it. The whole
 * selection goes, as the wire wants. */
void ocg_transcript_poll_toggle(uint64_t mid, uint8_t idx);
int ocg_transcript_pt_in(ocg_rectf r, int x, int y);
/* Both axes. Every caller that means "the message under the pointer" wants this
 * one — see the note on msgrow. */
int ocg_transcript_msgrow_at(int x, int y);
/* The channel reference under the pointer anywhere in the transcript, or 0. */
uint64_t ocg_transcript_chanref_under(int x, int y);
/* The link under the pointer anywhere in the transcript: 1 for a bare address,
 * 2 for a labelled link (its address in `out`), or 0. */
int ocg_transcript_link_under(int x, int y, char *out, size_t cap);
/* Every link and #channel reference in the messages shown within `vis`, as a
 * control (message.<id>.link.<k>): pressed, it opens as a click on it does. */
void ocg_transcript_publish_links(ocg_rectf vis);
/* Hand it to the shell. The scheme set is enforced in the PARSER (only http and
 * https produce a span), which is what keeps a message from pointing this call
 * at `file://` or anything else the OS would happily open — so the check lives
 * where both frontends inherit it rather than here. Re-checked anyway: this is
 * the call that does the damage, and a one-line guard at the dangerous end is
 * worth more than the assumption that every future caller kept the invariant. */
void ocg_transcript_link_open(const char *url);
/* A labelled link's text can say anything while it points elsewhere, which is
 * the shape a phishing message takes (MARKDOWN.md §4). So one is opened only
 * after saying where it goes: its host, then the full address, and a choice. A
 * bare address needs none of this -- it is its own label. */
void ocg_transcript_link_open_labelled(ocg_window *hwnd, const char *url);
int ocg_transcript_selection_start(ocg_window *hwnd, int x, int y);
/* The transcript's half of word selection: double-click selects the word under the
 * pointer, triple-click the whole message. Same positions ocg_transcript_selection_start uses,
 * so ocg_transcript_copy_selection needs to know nothing about how the range was made. */
int ocg_transcript_selection_word(ocg_window *hwnd, int x, int y, int whole_message);
void ocg_transcript_selection_update(int x, int y);
void ocg_transcript_selection_end(void);
/* Copy the current transcript selection to the clipboard as Unicode text. */
void ocg_transcript_copy_selection(ocg_window *hwnd);

#endif /* OCG_TRANSCRIPT_H */
