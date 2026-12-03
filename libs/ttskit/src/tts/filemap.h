/* A file mapped read-only, as the model's data is read in place by the
 * converter that makes it (voice_pack.c). Linux only. */
#ifndef TTS_FILEMAP_H
#define TTS_FILEMAP_H

#include <stddef.h>

typedef struct { const unsigned char *p; size_t n; } tts_filemap;

/* Map `path` whole into `m`. 0, or -1 when it cannot be opened, is empty or
 * cannot be mapped (then `m` is empty). */
int  tts_filemap_open(const char *path, tts_filemap *m);
/* Unmap it; `m` is empty after. */
void tts_filemap_close(tts_filemap *m);

#endif /* TTS_FILEMAP_H */
