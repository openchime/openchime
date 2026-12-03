/* Where the preferences are on Windows (config.h, config.priv.h):
 * %LOCALAPPDATA%\openchime. LOCALAPPDATA rather than APPDATA on purpose: these
 * preferences are deliberately machine-local -- the `workspace` key names the
 * server *this box* connects to -- and APPDATA roams with a domain profile. It
 * is also where the Win32 GUI looks, so one machine has one openchime directory
 * rather than two. */
#include "ocui/config.priv.h"

#include <stdio.h>
#include <stdlib.h>

int ocui_config_dir(char *dir, size_t cap) {
    const char *base = getenv("LOCALAPPDATA");
    if (!base || !base[0]) base = getenv("APPDATA");
    if (!base || !base[0]) return -1;
    snprintf(dir, cap, "%s\\openchime", base);
    return 0;
}
