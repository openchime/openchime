/* The desktop's browser on Linux (browser.h): xdg-open, in a process that is
 * nobody's child and does not hold the terminal. */
#include "ocui/browser.h"

#include <fcntl.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

void ocui_browser_open(const char *url) {
    pid_t pid = fork();
    if (pid != 0) { if (pid > 0) waitpid(pid, NULL, 0); return; }
    if (fork() != 0) _exit(0);              /* the grandchild is nobody's zombie */
    int nul = open("/dev/null", O_RDWR);
    if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }   /* keep the terminal ours */
    execlp("xdg-open", "xdg-open", url, (char *)NULL);
    _exit(127);
}
