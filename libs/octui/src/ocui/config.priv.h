/* What the preferences' sources share: where this platform keeps them
 * (config.<platform>.c), which config.c reads and writes the file under. */
#ifndef OCUI_CONFIG_PRIV_H
#define OCUI_CONFIG_PRIV_H

#include <stddef.h>

/* The directory the preferences are in, its parent made if it was not there;
 * the directory itself is the caller's to make. 0, or -1 when the environment
 * names no place for it. */
int ocui_config_dir(char *dir, size_t cap);

#endif /* OCUI_CONFIG_PRIV_H */
