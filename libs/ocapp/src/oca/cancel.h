/*
 * OpenChime client — a wait another thread can end.
 *
 * Finding a workspace waits on servers for as long as they take (lookup.h):
 * no time limit ends it, only an answer, a refusal, a lost connection, or the
 * person giving up. This is the last: set by one thread, it wakes the socket
 * wait the other is in.
 */
#ifndef OCA_CANCEL_H
#define OCA_CANCEL_H

typedef struct oca_cancel oca_cancel;

oca_cancel *oca_cancel_new(void);
void oca_cancel_free(oca_cancel *c);
void oca_cancel_set(oca_cancel *c);
/* Whether `c` was set; a NULL one never is. */
int oca_cancelled(oca_cancel *c);
/* Until `fd` can be read (or, with `want_write`, written), or `c` is set. */
void oca_cancel_wait(oca_cancel *c, int fd, int want_write);

#endif /* OCA_CANCEL_H */
