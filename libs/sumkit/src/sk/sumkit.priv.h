/* sumkit's own declarations, shared by its sources (sumkit.h is the API, and
 * sumkit.file.h the mapped model file). */
#ifndef SK_SUMKIT_PRIV_H
#define SK_SUMKIT_PRIV_H

#include "nn/nnkit.h"
#include "sk/sumkit.h"
#include "sk/sumkit.file.h"

void     sk_seterr(char *err, size_t cap, const char *fmt, ...);

#endif
