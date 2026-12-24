/* The arithmetic decoder JBIG2 and JPEG 2000 share (pdfkit.mq.h). */
#include "pk/pdfkit.mq.h"

static const struct { uint16_t qe; uint8_t nmps, nlps, sw; } Q[47] = {
    {0x5601,1,1,1},{0x3401,2,6,0},{0x1801,3,9,0},{0x0AC1,4,12,0},{0x0521,5,29,0},{0x0221,38,33,0},{0x5601,7,6,1},{0x5401,8,14,0},{0x4801,9,14,0},{0x3801,10,14,0},{0x3001,11,17,0},{0x2401,12,18,0},
    {0x1C01,13,20,0},{0x1601,29,21,0},{0x5601,15,14,1},{0x5401,16,14,0},{0x5101,17,15,0},{0x4801,18,16,0},{0x3801,19,17,0},{0x3401,20,18,0},{0x3001,21,19,0},{0x2801,22,19,0},{0x2401,23,20,0},{0x2201,24,21,0},
    {0x1C01,25,22,0},{0x1801,26,23,0},{0x1601,27,24,0},{0x1401,28,25,0},{0x1201,29,26,0},{0x1101,30,27,0},{0x0AC1,31,28,0},{0x09C1,32,29,0},{0x08A1,33,30,0},{0x0521,34,31,0},{0x0441,35,32,0},{0x02A1,36,33,0},
    {0x0221,37,34,0},{0x0141,38,35,0},{0x0111,39,36,0},{0x0085,40,37,0},{0x0049,41,38,0},{0x0025,42,39,0},{0x0015,43,40,0},{0x0009,44,41,0},{0x0005,45,42,0},{0x0001,45,43,0},{0x5601,46,46,0},
};

/* Past the end it reads 0xFF for ever, as both standards have it. */
static int at(const pk_mq *d, int k) { return d->p + k < d->end ? d->p[k] : 0xFF; }
static void bytein(pk_mq *d) {
    if (at(d, 0) == 0xFF) {
        if (at(d, 1) > 0x8F) { d->c += 0xFF00; d->ct = 8; }
        else { d->p++; d->c += (uint32_t)at(d, 0) << 9; d->ct = 7; }
    } else { d->p++; d->c += (uint32_t)at(d, 0) << 8; d->ct = 8; }
}
void pk_mq_init(pk_mq *d, const uint8_t *p, size_t n) {
    d->p = p;
    d->end = p + n;
    d->c = (uint32_t)at(d, 0) << 16;
    bytein(d);
    d->c <<= 7;
    d->ct -= 7;
    d->a = 0x8000;
}
int pk_mq_bit(pk_mq *d, pk_mqcx *cx) {
    uint32_t qe = Q[cx->i].qe;
    int bit = cx->mps;
    d->a -= qe;
    if (d->c >> 16 < qe) {                              /* the lower part, the less probable unless they have crossed */
        if (d->a < qe) cx->i = Q[cx->i].nmps;
        else { bit ^= 1; if (Q[cx->i].sw) cx->mps ^= 1; cx->i = Q[cx->i].nlps; }
        d->a = qe;
    } else {
        d->c -= qe << 16;
        if (d->a & 0x8000) return bit;
        if (d->a < qe) { bit ^= 1; if (Q[cx->i].sw) cx->mps ^= 1; cx->i = Q[cx->i].nlps; }
        else cx->i = Q[cx->i].nmps;
    }
    do { if (!d->ct) bytein(d); d->a <<= 1; d->c <<= 1; d->ct--; } while (!(d->a & 0x8000));
    return bit;
}
