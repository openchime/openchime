/* The test harness's line to its driver in a browser (harness.h). A page has no
 * socket to dial: the driver is on the browser's DevTools connection, and puts
 * `ocHarness` in the page before any of its scripts (tests/nightly/browser.h).
 * A command is a line in ocHarness.todo; the client waits for one as it waits
 * for anything else in a page, its stack put by (Asyncify), so the page's own
 * events, its sockets and its sound go on meanwhile; ocHarness.done takes the
 * answer. A page with no ocHarness is not driven, whatever the build. */
#ifdef OC_HARNESS   /* the harness build only (harness.h) */
#include <emscripten.h>

#include "ocg/harness.h"

EM_JS(int, page_driven, (void), { return globalThis.ocHarness ? 1 : 0; });

EM_ASYNC_JS(int, page_next, (char *buf, int cap), {
    const h = globalThis.ocHarness;
    while (!h.todo.length) await new Promise((r) => { h.wake = r; });
    const line = h.todo.shift();
    if (lengthBytesUTF8(line) >= cap) return -1;
    stringToUTF8(line, buf, cap);
    return lengthBytesUTF8(line);
});

EM_JS(void, page_done, (const char *line), { globalThis.ocHarness.done(UTF8ToString(line)); });

EM_JS(double, page_wall, (void), { return globalThis.ocHarness.wall; });

int ocg_harness_page_driven(void) { return page_driven(); }
uint64_t ocg_harness_page_wall_ms(void) { return (uint64_t)page_wall(); }

int ocg_harness_dial(const char *host, int port, const char *token) {
    (void)host; (void)port; (void)token;
    return 0;   /* the driver has been there since before the page's scripts */
}
int ocg_harness_read_line(char *buf, size_t cap) { return page_next(buf, (int)cap); }
/* The pixels are the browser's to give (Page.captureScreenshot): none here. */
int ocg_harness_reply(const char *line, const void *bin, size_t bin_len) {
    (void)bin; (void)bin_len;
    page_done(line);
    return 0;
}
void ocg_harness_close(void) {}
#endif /* OC_HARNESS */
