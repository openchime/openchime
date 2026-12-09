/*
 * OpenChime — OS notifications where the platform's own are not built yet
 * (osnotify.h). Nothing can be raised: every call says so, and the frontend's
 * fallback and the badges carry the notification instead. In the test builds,
 * with the harness's server on, it answers as the Linux build's does
 * (osnotify.harness.c).
 */

#include "ocp/osnotify.h"

#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
static int g_forced_off;
#define HARNESS (ocp_osn_harness_active())
#else
#define HARNESS 0
#endif

int ocp_osn_init(const char *app_id, const char *display_name, void *window, unsigned tray_id,
                ocp_osn_action_cb cb) {
    (void)app_id; (void)display_name; (void)window; (void)tray_id;
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    if (HARNESS) return ocp_osn_harness_init(cb);
#endif
    (void)cb;
    return 0;
}

int ocp_osn_available(void) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    if (HARNESS) return !g_forced_off;
#endif
    return 0;
}

unsigned ocp_osn_caps(void) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    if (HARNESS) return g_forced_off ? 0 : ocp_osn_harness_caps_now();
#endif
    return 0;
}

int ocp_osn_show(const ocp_osn *n) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    if (HARNESS) return g_forced_off ? OCP_OSN_NOT_SHOWN : ocp_osn_harness_show(n);
#endif
    (void)n;
    return OCP_OSN_NOT_SHOWN;
}

int ocp_osn_withdraw(const char *key, const char *group) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    if (HARNESS) return key && group && !g_forced_off ? ocp_osn_harness_withdraw(key, group) : 0;
#endif
    (void)key; (void)group;
    return 0;
}

int ocp_osn_withdraw_group(const char *group) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    if (HARNESS) return group && !g_forced_off ? ocp_osn_harness_withdraw(NULL, group) : 0;
#endif
    (void)group;
    return 0;
}

void ocp_osn_test_unavailable(int on) {
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
    g_forced_off = on;
#else
    (void)on;
#endif
}

void ocp_osn_done(void) {}
