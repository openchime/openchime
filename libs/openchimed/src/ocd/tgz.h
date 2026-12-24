#ifndef OCD_TGZ_H
#define OCD_TGZ_H

/* A .tar.gz written and read as a stream: plain files only, each held in no more
 * memory than a buffer of it. The same files in the same order are the same
 * archive, byte for byte. */

#include <stddef.h>
#include <stdint.h>

typedef struct ocd_tgz ocd_tgz;

/* Into `fd`, which stays the caller's; each file dated `mtime_s`. NULL: no memory. */
ocd_tgz *ocd_tgz_create(int fd, uint64_t mtime_s);
/* The next file, of exactly `size` bytes, given by ocd_tgz_data in as many pieces as
 * suit. -1 for a name over 99 bytes, or the one before not given whole. */
int  ocd_tgz_file(ocd_tgz *t, const char *name, uint64_t size);
int  ocd_tgz_data(ocd_tgz *t, const void *p, size_t n);
/* The archive's end. 0, or -1 when any of it could not be written. */
int  ocd_tgz_finish(ocd_tgz *t);
void ocd_tgz_free(ocd_tgz *t);

/* What is told of an archive as it is read: each file, its bytes in order, and that it
 * was whole. Anything but 0 ends the reading there. */
typedef struct {
    int (*file)(void *ctx, const char *name, uint64_t size);
    int (*data)(void *ctx, const uint8_t *p, size_t n);
    int (*whole)(void *ctx);
} ocd_tgz_reader;

/* All of `fd` from where it is: 0 when it is one whole archive and nothing after it.
 * -1 with why in `err`, left as it was when a callback ended it. A folder in it is
 * passed over; a link, or anything else that is not a file, is refused. */
int ocd_tgz_read(int fd, const ocd_tgz_reader *r, void *ctx, char *err, size_t errcap);

#endif /* OCD_TGZ_H */
