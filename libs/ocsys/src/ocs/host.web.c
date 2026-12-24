/* A page does not know its machine's name (host.h). */
#include "ocs/host.h"

const char *ocs_os_name(void) { return ""; }
void ocs_host_name(char *out, size_t cap) { if (cap) out[0] = '\0'; }
