/* The machine's cores on Linux (cpu.h). */
#include "ocs/cpu.h"

#include <unistd.h>

int ocs_cpu_work_threads(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}
