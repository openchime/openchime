/* The test harness's line to its driver in a browser (harness.h): none. The
 * browser has no socket to dial: no harness there. */
#ifdef OC_HARNESS   /* the harness build only (harness.h) */
#include "ocg/harness.h"

int  ocg_harness_dial(const char *host, int port, const char *token) { (void)host; (void)port; (void)token; return -1; }
int  ocg_harness_read_line(char *buf, size_t cap) { (void)buf; (void)cap; return -1; }
int  ocg_harness_reply(const char *line, const void *bin, size_t bin_len) { (void)line; (void)bin; (void)bin_len; return -1; }
void ocg_harness_close(void) {}
#endif /* OC_HARNESS */
