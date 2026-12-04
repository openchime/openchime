/* A page's worker pool (cpu.h): three threads to spare, whatever the cores. */
#include "ocs/cpu.h"

int ocs_cpu_work_threads(void) { return 3; }
