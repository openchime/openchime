/* The machine's cores on Windows (cpu.h). */
#include "ocs/cpu.h"

#include <windows.h>

int ocs_cpu_work_threads(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (int)si.dwNumberOfProcessors;
}
