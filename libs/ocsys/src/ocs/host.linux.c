/* The machine's name on Linux (host.h). */
#include "ocs/host.h"

#include <stdio.h>
#include <unistd.h>

const char *ocs_os_name(void) { return "Linux"; }

void ocs_host_name(char *out, size_t cap) {
    char n[256] = "";
    if (gethostname(n, sizeof n - 1) != 0) n[0] = '\0';
    snprintf(out, cap, "%s", n);
}
