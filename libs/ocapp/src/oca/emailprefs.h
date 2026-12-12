/* A person's email settings in words (REQ-365 to REQ-367), as the terminal
 * shows and takes them: `mentions 30; digest weekdays 08:00; devices on`. */
#ifndef OCA_EMAILPREFS_H
#define OCA_EMAILPREFS_H

#include "ocw/protocol.h"

#include <stddef.h>

/* The settings as that one line. */
void oca_email_prefs_words(const ocw_email_prefs *p, char *out, size_t cap);
/* The line read back into `*p`, where a part it leaves out keeps what it had:
 * `mentions off|10|30|60|240`, `digest off`, or `digest` with its days
 * (`weekdays`, `daily` or `mon,wed`) and its time, and `devices on|off`. 0, or
 * -1 with `*p` as it was. */
int  oca_email_prefs_read(const char *line, ocw_email_prefs *p);

#endif /* OCA_EMAILPREFS_H */
