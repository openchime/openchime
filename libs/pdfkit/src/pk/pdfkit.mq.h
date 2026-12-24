/* The arithmetic decoder JBIG2 and JPEG 2000 share (ITU-T T.88 Annex E, T.800 Annex C). */
#ifndef PK_PDFKIT_MQ_H
#define PK_PDFKIT_MQ_H

#include <stddef.h>
#include <stdint.h>

typedef struct { const uint8_t *p, *end; uint32_t c, a; int ct; } pk_mq;
typedef struct { uint8_t i, mps; } pk_mqcx;

void pk_mq_init(pk_mq *d, const uint8_t *p, size_t n);
int  pk_mq_bit(pk_mq *d, pk_mqcx *cx);

#endif /* PK_PDFKIT_MQ_H */
