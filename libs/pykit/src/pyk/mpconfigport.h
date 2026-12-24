/* What MicroPython is built with (external/micropython, py/mpconfig.h): the
 * language, no operating system. It includes this file by its name. A module
 * or a built-in that could reach a file, a socket, another program or a wait is
 * off, and so is every one with state of its own outside the interpreter's.
 * pykit.priv.h, included before every source of MicroPython's, does the rest. */
#ifndef PYK_MPCONFIGPORT_H
#define PYK_MPCONFIGPORT_H

#include <port/mpconfigport_common.h>
#include <stddef.h>
#include <stdint.h>

#define MICROPY_CONFIG_ROM_LEVEL            (MICROPY_CONFIG_ROM_LEVEL_EXTRA_FEATURES)

/* The language: every integer exact, floats in double, line numbers in errors. */
#define MICROPY_LONGINT_IMPL                (MICROPY_LONGINT_IMPL_MPZ)
#define MICROPY_FLOAT_IMPL                  (MICROPY_FLOAT_IMPL_DOUBLE)
#define MICROPY_ENABLE_COMPILER             (1)
#define MICROPY_ENABLE_SOURCE_LINE          (1)
#define MICROPY_ERROR_REPORTING             (MICROPY_ERROR_REPORTING_DETAILED)
#define MICROPY_PY_RE_MATCH_GROUPS          (1)
#define MICROPY_PY_RE_MATCH_SPAN_START_END  (1)
/* The compiler does not check its own stack, so an app's code cannot call it. */
#define MICROPY_PY_BUILTINS_EVAL_EXEC       (0)
#define MICROPY_PY_BUILTINS_COMPILE         (0)
#define MICROPY_PY_BUILTINS_EXECFILE        (0)

/* The heap: grown a piece at a time from pykit's accounting. */
#define MICROPY_ENABLE_GC                   (1)
#define MICROPY_ENABLE_FINALISER            (0)
#define MICROPY_GC_SPLIT_HEAP               (1)
#define MICROPY_GC_SPLIT_HEAP_AUTO          (1)
void *pyk_plat_alloc(size_t n);
void  pyk_plat_free(void *p);
#define MP_PLAT_ALLOC_HEAP(n)               pyk_plat_alloc(n)
#define MP_PLAT_FREE_HEAP(p)                pyk_plat_free(p)

/* The stops: pykit's flag looked at on each branch, and MicroPython's own way
 * out, which no `except` or `finally` sees. */
#define MICROPY_STACK_CHECK                 (1)
#define MICROPY_NLR_SETJMP                  (1)
#define MICROPY_ENABLE_VM_ABORT             (1)
#define MICROPY_ENABLE_SCHEDULER            (0)
#define MICROPY_KBD_EXCEPTION               (0)
extern volatile int *pyk_over(void);
void mp_sched_vm_abort(void);
#define MICROPY_VM_HOOK_LOOP                if (*pyk_over()) mp_sched_vm_abort();

/* Nothing ambient. */
#define MICROPY_ENABLE_EXTERNAL_IMPORT      (0)
#define MICROPY_READER_POSIX                (0)
#define MICROPY_VFS                         (0)
#define MICROPY_PY_THREAD                   (0)
#define MICROPY_PY_BUILTINS_INPUT           (0)
#define MICROPY_PY_BUILTINS_HELP            (0)
#define MICROPY_HELPER_REPL                 (0)
#define MICROPY_PY_IO                       (0)
#define MICROPY_PY_SYS                      (0)
#define MICROPY_PY_SYS_PS1_PS2              (0)
#define MICROPY_PY_OS                       (0)
#define MICROPY_PY_TIME                     (0)
#define MICROPY_PY_RANDOM                   (0)
#define MICROPY_PY_SELECT                   (0)
#define MICROPY_PY_ASYNCIO                  (0)
#define MICROPY_PY_MACHINE                  (0)
#define MICROPY_PY_UCTYPES                  (0)
#define MICROPY_PY_MICROPYTHON              (0)
#define MICROPY_PY_GC                       (0)
#define MICROPY_PY_PLATFORM                 (0)
#define MICROPY_PY_VFS                      (0)
#define MICROPY_PY_FRAMEBUF                 (0)
#define MICROPY_PY_DEFLATE                  (0)
#define MICROPY_PY_BINASCII_CRC32           (0)
#define MICROPY_PY_HEAPQ                    (0)
#define MICROPY_PY_CMATH                    (0)
#define MICROPY_PY_ERRNO                    (0)
#define MICROPY_PY_ARRAY                    (0)

#endif
