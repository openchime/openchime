/* A file mapped read-only, as a model's engine reads it in place: the speech
 * data, the recognizer and the converters that make them. Linux only. */
#ifndef OCS_FILEMAP_H
#define OCS_FILEMAP_H

#include <stddef.h>

typedef struct { const unsigned char *p; size_t n; } ocs_filemap;

/* Map `path` whole into `m`. 0, or -1 when it cannot be opened, is empty or
 * cannot be mapped (then `m` is empty). */
int  ocs_filemap_open(const char *path, ocs_filemap *m);
/* Unmap it; `m` is empty after. */
void ocs_filemap_close(ocs_filemap *m);

#endif
