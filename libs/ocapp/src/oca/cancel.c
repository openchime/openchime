/*
 * OpenChime client — a wait another thread can end. See cancel.h.
 */

#include "ocn/sock.h"

#include "oca/cancel.h"

#include <stdatomic.h>
#include <stdlib.h>

struct oca_cancel { atomic_int set; ocn_wake wake; };

oca_cancel *oca_cancel_new(void) {
    oca_cancel *c = malloc(sizeof *c);
    if (!c) return NULL;
    atomic_init(&c->set, 0);
    if (ocn_wake_open(&c->wake) != 0) { free(c); return NULL; }
    return c;
}

void oca_cancel_free(oca_cancel *c) {
    if (!c) return;
    ocn_wake_close(&c->wake);
    free(c);
}

void oca_cancel_set(oca_cancel *c) {
    atomic_store(&c->set, 1);
    ocn_wake_signal(&c->wake);          /* left unread: every later wait ends at once too */
}

int oca_cancelled(oca_cancel *c) { return c && atomic_load(&c->set); }

void oca_cancel_wait(oca_cancel *c, int fd, int want_write) {
    if (c) ocn_poll_wake(fd, want_write, &c->wake, -1);
    else   ocn_poll(fd, want_write, -1);
}
