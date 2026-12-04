/* Where the preferences are on Linux (config.h, config.priv.h):
 * $XDG_CONFIG_HOME/openchime, else ~/.config/openchime. */
#include "ocui/config.priv.h"
#include "ocs/port.h"

#include <stdio.h>
#include <stdlib.h>

int ocui_config_dir(char *dir, size_t cap) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) {
        ocs_mkdir(xdg);                              /* ensure the base exists */
        snprintf(dir, cap, "%s/openchime", xdg);
        return 0;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0]) return -1;
    char base[700];
    snprintf(base, sizeof base, "%s/.config", home);
    ocs_mkdir(base);
    snprintf(dir, cap, "%s/.config/openchime", home);
    return 0;
}
