#include "oca/queue.h"

#include <stdlib.h>

void oca_queue_init(oca_queue *q) {
    ocs_mutex_init(&q->mu);
    ocs_cond_init(&q->cv);
    q->head = q->tail = NULL;
    q->pushed = 0;
}

void oca_queue_destroy(oca_queue *q) {
    for (oca_qnode *n = q->head; n; ) { oca_qnode *nx = n->next; free(n); n = nx; }
    q->head = q->tail = NULL;
    ocs_mutex_destroy(&q->mu);
    ocs_cond_destroy(&q->cv);
}

void oca_queue_push(oca_queue *q, void *item) {
    oca_qnode *n = malloc(sizeof *n);
    if (!n) return;
    n->item = item;
    n->next = NULL;
    ocs_mutex_lock(&q->mu);
    if (q->tail) q->tail->next = n; else q->head = n;
    q->tail = n;
    q->pushed++;
    ocs_cond_signal(&q->cv);
    ocs_mutex_unlock(&q->mu);
}

uint64_t oca_queue_pushed(oca_queue *q) {
    ocs_mutex_lock(&q->mu);
    uint64_t n = q->pushed;
    ocs_mutex_unlock(&q->mu);
    return n;
}

static void *pop_locked(oca_queue *q) {
    oca_qnode *n = q->head;
    if (!n) return NULL;
    q->head = n->next;
    if (!q->head) q->tail = NULL;
    void *item = n->item;
    free(n);
    return item;
}

void *oca_queue_try_pop(oca_queue *q) {
    ocs_mutex_lock(&q->mu);
    void *item = pop_locked(q);
    ocs_mutex_unlock(&q->mu);
    return item;
}
