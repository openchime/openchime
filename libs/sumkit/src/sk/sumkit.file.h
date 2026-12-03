/* A summary model file (summary.bin) as sumkit maps it: its bytes, its
 * configuration and its tensors, which the engine runs and the daemon's model
 * check reads (openchimed --sum-check). Implemented by sumkit.c and
 * sumkit.model.c. */
#ifndef SK_SUMKIT_FILE_H
#define SK_SUMKIT_FILE_H

#include <stddef.h>
#include <stdint.h>

#include "sk/sumkit.h"

struct sk_file {
    const uint8_t *p;
    size_t         n;
    int            mapped;
    uint32_t       full;
    sk_config      cfg;
    sk_tensor     *t;
    size_t         count;
};

#endif /* SK_SUMKIT_FILE_H */
