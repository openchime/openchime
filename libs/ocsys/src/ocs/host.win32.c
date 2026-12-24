/* The machine's name on Windows (host.h). */
#include "ocs/host.h"

#include <stdio.h>
#include <windows.h>

const char *ocs_os_name(void) { return "Windows"; }

void ocs_host_name(char *out, size_t cap) {
    char n[MAX_COMPUTERNAME_LENGTH + 1] = "";
    DWORD len = sizeof n;
    if (!GetComputerNameA(n, &len)) n[0] = '\0';
    snprintf(out, cap, "%s", n);
}
