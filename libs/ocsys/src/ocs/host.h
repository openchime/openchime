/* What this machine is called, and its system. */
#ifndef OCS_HOST_H
#define OCS_HOST_H

#include <stddef.h>

/* "Linux" or "Windows"; "" in a browser, which does not say. */
const char *ocs_os_name(void);
/* The machine's own name, cut to fit; "" when it has none. */
void ocs_host_name(char *out, size_t cap);

#endif /* OCS_HOST_H */
