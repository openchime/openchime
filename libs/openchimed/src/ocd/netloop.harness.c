/* The event loop (netloop.h): a test harness's clock, CLOCK_ADVANCE
 * (PROTOCOL.md §5.16s, TESTING.md §2.2c). The harness and test builds only,
 * with the test hooks on; to any other daemon it is a type it does not know. */
#if defined(OC_HARNESS) || defined(OC_TEST_SEAMS)
#include "ocd/netloop.priv.h"
#include "ocd/harness.h"
#include "ocs/clock.h"

/* Both clocks moved by `ms`: every timed wait is woken and has looked again
 * (the clock settles, harness.h), every sweep whose interval has passed runs,
 * and the answer waits, as SYNC's does, until every job and every piece of
 * work off the writer that started is done and sent (ocd_nl_sync_try). Taken
 * before the connection signs in too: the driver's clock connection never
 * does. */
int ocd_nl_frame_clock_advance_harness(int ep, conn **conns, conn *c, ocd_dbwriter *dbw, ocw_rbuf p) {
    static uint64_t last_sweep;
    ocw_clock_advance_harness a;
    if (ocw_decode_clock_advance_harness(&p, &a) != OCW_OK) return -1;
    if (!c->clock_pending) ocd_nl_syncs_pending++;
    c->clock_pending = 1;
    c->clock_conn = 1;
    ocd_nl_src_count_del(c);
    c->clock_token = a.token;
    ocs_clock_advance(a.ms);
    ocd_nl_loop_sweeps(ep, conns, dbw, &last_sweep);
    ocd_nl_io_settle_harness(c);
    if (ocd_nl_sync_try(c, dbw) != 0) return -1;
    return FRAME_NEXT;
}
#endif
