/* A file mapped read-only, as the model's data is read in place by the
 * converter that makes it (recognizer_pack.c). Linux only. */
#ifndef STT_FILEMAP_H
#define STT_FILEMAP_H

#include <stddef.h>

typedef struct { const unsigned char *p; size_t n; } stt_filemap;

/* Map `path` whole into `m`. 0, or -1 when it cannot be opened, is empty or
 * cannot be mapped (then `m` is empty). */
int  stt_filemap_open(const char *path, stt_filemap *m);
/* Unmap it; `m` is empty after. */
void stt_filemap_close(stt_filemap *m);

#endif /* STT_FILEMAP_H */
