/* What the machine has to give a library's own work. */
#ifndef OCS_CPU_H
#define OCS_CPU_H

/* The threads a codec may take for its own work: one a core -- but in a
 * browser three, whatever the cores. A page's threads are Web Workers from a
 * pool of fixed size (WEB.md): a codec that took one per core would drain it,
 * and a thread the pool cannot give never starts while the page's thread is
 * busy. */
int ocs_cpu_work_threads(void);

#endif /* OCS_CPU_H */
