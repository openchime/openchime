/* Included before every source of MicroPython's, and by pykit's own: what makes
 * one copy of it serve many apps, with none of its files changed.
 *
 * MicroPython keeps everything it knows in one global, mp_state_ctx. Once its
 * declaration has been read, the name is made to mean the state of the app this
 * thread is running. One constant of MicroPython's (its __main__ module) takes
 * an address inside the state where a call may not stand, outside any function;
 * there the name means pyk_no_app, which nothing reads: each app has a
 * __main__ of its own (pykit.c).
 *
 * An assertion of MicroPython's that fails ends the app's run, not the daemon. */
#ifndef PYK_PYKIT_PRIV_H
#define PYK_PYKIT_PRIV_H

#define __assert_fail pyk_broken
#include <assert.h>

_Noreturn void pyk_broken(const char *what, const char *file, unsigned line, const char *fn);

/* Some of its declarations are there only once these have been read. */
#include <stdarg.h>
#include <stdio.h>
#include "py/mpstate.h"

/* The same for as long as one app runs on a thread, so asked once a function. */
struct _mp_state_ctx_t *pyk_ctx(void) __attribute__((const));
extern struct _mp_state_ctx_t pyk_no_app;

#define mp_state_ctx (*__builtin_choose_expr(sizeof(__func__) == 1, &pyk_no_app, pyk_ctx()))

#endif
