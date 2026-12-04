/*
 * OpenChime client — thread-safe pointer queue (ARCH-62).
 *
 * A mutex+condvar FIFO of opaque pointers, one each way between the UI thread
 * and the network thread (the same shape as the daemon's net↔dbwriter queue).
 * The UI thread uses oca_queue_try_pop (non-blocking, drained each frame); the
 * network thread polls with try_pop too.
 */

#ifndef OCA_QUEUE_H
#define OCA_QUEUE_H

#include <stdint.h>

#include "ocs/thread.h"

typedef struct oca_qnode { void *item; struct oca_qnode *next; } oca_qnode;

typedef struct {
    ocs_mutex mu;
    ocs_cond  cv;
    oca_qnode       *head, *tail;
    uint64_t        pushed;      /* items ever pushed (oca_queue_pushed) */
} oca_queue;

void  oca_queue_init(oca_queue *q);
void  oca_queue_destroy(oca_queue *q);      /* frees remaining nodes (not items) */
void  oca_queue_push(oca_queue *q, void *item);
void *oca_queue_try_pop(oca_queue *q);      /* NULL if empty */
uint64_t oca_queue_pushed(oca_queue *q);    /* how many items were ever pushed */

#endif /* OCA_QUEUE_H */
