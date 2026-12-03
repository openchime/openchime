/* The desktop's browser on Windows (browser.h): the shell's own opener. */
#include "ocui/browser.h"

#include <windows.h>
#include <shellapi.h>

void ocui_browser_open(const char *url) {
    ShellExecuteA(NULL, "open", url, NULL, NULL, SW_SHOWNORMAL);
}
