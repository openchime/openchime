/* The daemon's harness (harness.h). The harness and test builds only. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
#include "ocd/harness.h"

#include "ocd/config.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <arpa/inet.h>
#include <unistd.h>

static uint32_t g_work;
static int      g_wake_fd = -1;

void ocd_harness_work_begin(void) { __atomic_add_fetch(&g_work, 1, __ATOMIC_ACQ_REL); }

void ocd_harness_work_end(void) {
    uint32_t left = __atomic_sub_fetch(&g_work, 1, __ATOMIC_ACQ_REL);
    int fd = __atomic_load_n(&g_wake_fd, __ATOMIC_ACQUIRE);
    if (left == 0 && fd >= 0) {
        uint64_t one = 1;
        ssize_t w = write(fd, &one, sizeof one);
        (void)w;
    }
}

uint32_t ocd_harness_work_count(void) { return __atomic_load_n(&g_work, __ATOMIC_ACQUIRE); }

void ocd_harness_work_wake_fd(int fd) { __atomic_store_n(&g_wake_fd, fd, __ATOMIC_RELEASE); }

void ocd_harness_work_reset(void) { __atomic_store_n(&g_work, 0, __ATOMIC_RELEASE); }

int ocd_harness_resolve(const char *name, char *addr, size_t acap, char *port, size_t pcap) {
    const char *map = ocd_config_get()->harness.resolve;
    if (!map || !*map) return -1;
    /* An address is no name: it is dialled as it is. */
    unsigned char sa[16];
    if (name && (inet_pton(AF_INET, name, sa) == 1 || inet_pton(AF_INET6, name, sa) == 1)) return -1;
    size_t nl = name ? strlen(name) : 0;
    for (const char *p = map; *p; ) {
        size_t n = strcspn(p, ",");
        const char *eq = memchr(p, '=', n);
        if (eq && (size_t)(eq - p) == nl && nl && !strncasecmp(p, name, nl)) {
            char v[160];
            snprintf(v, sizeof v, "%.*s", (int)(n - (size_t)(eq - p) - 1), eq + 1);
            if (!strncmp(v, "driver:", 7)) {
                char *colon = strrchr(v + 7, ':');
                if (!colon) return 0;
                *colon = '\0';
                snprintf(addr, acap, "%s", v + 7);
                snprintf(port, pcap, "%s", colon + 1);
                return 2;
            }
            snprintf(addr, acap, "%s", v);
            return 1;
        }
        p += n + (p[n] == ',');
    }
    return 0;
}
#endif
