/* What the parts of dispatch share and nothing else uses (STRUCTURE.md §4). */
#ifndef OCG_DISPATCH_PRIV_H
#define OCG_DISPATCH_PRIV_H

#include "ocg/dispatch.h"

enum { OCG_SV_CMD_COPY = 2711, OCG_SV_CMD_SAVE = 2712, OCG_SV_CMD_EDIT = 2715 };

enum { OCG_SRC_CMD_COPY = 2713 };

/* Copy fingerprint, and View certificate: the question's two footer actions. */
enum { OCG_CERT_CMD_COPY = 2700, OCG_CERT_CMD_VIEW = 2701 };

enum { OCG_ABOUT_CMD_COPY = 2702 };

extern int  ocg_dispatch_modal_entering;
/* Set while a dialog that is about the open thread is being entered (the
 * jump-to-date calendar), so the thread stays open under it. */
extern int ocg_dispatch_modal_keep_thread;

/* Throw a draft away (REQ-223, REQ-228): the stored copy, everywhere it is synced
 * -- an empty body deletes -- and this client's copy of it too. The composer keeps
 * the last conversation's text while another view is up, and leaving that
 * conversation writes what the composer holds, so without clearing it here the
 * draft would come straight back. `cid` 0 is the unaddressed draft (REQ-229). */
void ocg_dispatch_draft_delete(uint64_t cid, uint64_t root);

#endif /* OCG_DISPATCH_PRIV_H */
