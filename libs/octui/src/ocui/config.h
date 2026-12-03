/*
 * OpenChime TUI — machine-local preferences (theme/mouse/layout live on the
 * terminal, so they belong here, not in the daemon). Loaded from
 * $XDG_CONFIG_HOME/openchime/config (or ~/.config/openchime/config), which is
 * created with commented defaults on first run. Portable, cross-device settings
 * live in the daemon's per-(user, client_type) settings bucket instead.
 */

#ifndef OCUI_CONFIG_H
#define OCUI_CONFIG_H

typedef struct {
    int  mouse;              /* 1 = enable mouse (click to focus, wheel to scroll) */
    int  members_panel;      /* 0 off · 1 always · 2 auto (hide when < ~74 cols) */
    int  channels_width;     /* Channels panel width, columns */
    int  members_width;      /* Members panel width, columns */
    int  time_24h;           /* 1 = 24-hour timestamps, 0 = 12-hour */
    char workspace[192];      /* default workspace to connect to (optional) */
} ocui_tui_prefs;

/* Built-in defaults. */
void ocui_tui_prefs_defaults(ocui_tui_prefs *c);

/* Load the config into *c (defaults applied first). Creates the file with
 * commented defaults if it doesn't exist. Best-effort: any parse/IO error leaves
 * the defaults in place. */
void ocui_tui_prefs_load(ocui_tui_prefs *c);

#endif /* OCUI_CONFIG_H */
