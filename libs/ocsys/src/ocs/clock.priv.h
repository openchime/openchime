/* What the clock's sources share: the platform's own clocks
 * (clock.<platform>.c), which clock.c reads while the clock is not held. */
#ifndef OCS_CLOCK_PRIV_H
#define OCS_CLOCK_PRIV_H

#include <stdint.h>

uint64_t ocs_clock_real_mono_ms(void);
uint64_t ocs_clock_real_wall_ms(void);

#endif /* OCS_CLOCK_PRIV_H */
