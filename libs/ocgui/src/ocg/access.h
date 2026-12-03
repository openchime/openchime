/* The accessibility tree of the whole window, published to the platform after
 * every frame (ARCH-99, REQ-269): each surface's items, their names, roles and
 * actions, and the focus. */
#ifndef OCG_ACCESS_H
#define OCG_ACCESS_H

#include "ocg/ui.h"
#include "ocg/activity.h"
#include "ocg/admin.h"
#include "ocg/bars.h"
#include "ocg/calls.h"
#include "ocg/composer.h"
#include "ocg/draw.h"
#include "ocg/emoji.h"
#include "ocg/field.h"
#include "ocg/files.h"
#include "ocg/header.h"
#include "ocg/history.h"
#include "ocg/jumpcal.h"
#include "ocg/members.h"
#include "ocg/menu.h"
#include "ocg/modal.h"
#include "ocg/msgtext.h"
#include "ocg/notify.h"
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
#include "ocg/workspaces.h"
#include "ocg/wsmgr.h"

/* Clip `r` to the current surface. Returns 0 when nothing of it is left. */
/* What was last published, for the harness's `tree` and click-by-id. */
ocg_acc_item *ocg_access_acc_last(void);          /* OCG_ACC_MAX of them */
int           ocg_access_acc_last_n(void);

/*
 * Built from the SAME arrays the paint pass hit-tests against — g_rows for the
 * sidebar, g_msgrows for the transcript, g_ed_box for the composer — so the
 * accessible tree and the visible one cannot describe different layouts. Called
 * immediately after render_scene, while those arrays describe this frame.
 *
 * Rects are converted to device pixels here, which keeps every DPI question on
 * this side of the seam; a11y.h only ever maps client to screen. */
void ocg_access_a11y_publish_scene(const oca_model *m);

#endif /* OCG_ACCESS_H */
