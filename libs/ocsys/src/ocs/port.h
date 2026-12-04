/*
 * Small POSIX-vs-Windows portability shims (ARCH-81): the libc calls whose
 * names or signatures differ, each under one name here so that no source
 * above this header asks which platform it is on. Threads live in thread.h;
 * sockets in ocn/sock.h. This is the leftovers.
 */

#ifndef OCS_PORT_H
#define OCS_PORT_H

#include <stdint.h>
#include <stdlib.h>
#include <time.h>

#ifdef _WIN32
#  include <direct.h>
#  include <windows.h>
#  define OCS_PATH_SEP '\\'
/* mingw's mkdir takes no mode argument. */
static inline int ocs_mkdir(const char *path) { return _mkdir(path); }
/* localtime_s and gmtime_s have reversed argument order and return errno_t. */
static inline struct tm *ocs_localtime_r(const time_t *t, struct tm *out) {
    return localtime_s(out, t) == 0 ? out : (struct tm *)0;
}
static inline struct tm *ocs_gmtime_r(const time_t *t, struct tm *out) {
    return gmtime_s(out, t) == 0 ? out : (struct tm *)0;
}
/* nanosleep -> Sleep(ms). Rounds up so a sub-ms request still yields. */
static inline int ocs_nanosleep(long ns) {
    Sleep((DWORD)((ns + 999999L) / 1000000L));
    return 0;
}
static inline void ocs_sleep_us(int64_t us) {
    if (us > 0) Sleep((DWORD)((us + 999) / 1000));
}
/* The process's time zone, as the TZ variable names one. */
static inline void ocs_set_tz(const char *tz) {
    _putenv_s("TZ", tz);
    _tzset();
}
#else
#  include <sys/stat.h>
#  define OCS_PATH_SEP '/'
static inline int ocs_mkdir(const char *path) { return mkdir(path, 0700); }
static inline struct tm *ocs_localtime_r(const time_t *t, struct tm *out) { return localtime_r(t, out); }
static inline struct tm *ocs_gmtime_r(const time_t *t, struct tm *out) { return gmtime_r(t, out); }
static inline int ocs_nanosleep(long ns) {
    struct timespec ts = { ns / 1000000000L, ns % 1000000000L };
    return nanosleep(&ts, (struct timespec *)0);
}
static inline void ocs_sleep_us(int64_t us) {
    if (us <= 0) return;
    struct timespec ts = { (time_t)(us / 1000000), (long)(us % 1000000) * 1000 };
    nanosleep(&ts, (struct timespec *)0);
}
/* The process's time zone, as the TZ variable names one. */
static inline void ocs_set_tz(const char *tz) {
    setenv("TZ", tz, 1);
    tzset();
}
#endif

/* Minutes east of UTC, right now. The daemon stores this per user because a
 * per-weekday quiet-hours schedule has to be evaluated on the user's own
 * calendar day and only the client side knows the zone (ARCH-103). Computed
 * from the difference the C library already knows about rather than parsed from
 * a zone name, so it needs no tzdata and follows daylight saving by itself.
 *
 * Lives here, beside the localtime shim it is built on, because both the
 * app-core (which sends it on connect) and a frontend (which sends it with a
 * schedule edit) need it, and they had no other header in common. */
static inline int ocs_utc_offset_min(void) {
    time_t now = time((time_t *)0);
    struct tm lt, gt;
    if (!ocs_localtime_r(&now, &lt)) return 0;
    if (!ocs_gmtime_r(&now, &gt)) return 0;
    int diff = (lt.tm_hour * 60 + lt.tm_min) - (gt.tm_hour * 60 + gt.tm_min);
    int dday = lt.tm_yday - gt.tm_yday;
    /* A year boundary makes tm_yday jump the wrong way (e.g. 0 - 364); only the
     * sign of the day difference is meaningful, not its size. */
    if (dday ==  1 || dday < -1) diff += 1440;
    if (dday == -1 || dday >  1) diff -= 1440;
    return diff;
}

#endif /* OCS_PORT_H */
