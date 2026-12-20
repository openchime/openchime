/*
 * The key central encrypts a workspace's mail to (docs/details/EMAIL.md §10,
 * ARCH-142): X25519, made by the daemon and kept in a file in its data directory,
 * the one before it beside it until central holds nothing for it.
 */
#ifndef OCD_MAILKEY_H
#define OCD_MAILKEY_H

#include <stddef.h>
#include <stdint.h>

#define OCD_MAILKEY_ROTATE_MS (90ull * 86400000ull)

typedef struct {
    uint8_t  sk[32], pk[32];
    char     id[17];               /* 16 hex: the start of SHA-256 over the public key */
    uint64_t made_ms;
    uint8_t  old_sk[32];           /* the key before, when there is one */
    char     old_id[17];           /* "" for none */
} ocd_mailkey;

/* The keys in `path`, made there when there are none: 0, or -1 with why. */
int  ocd_mailkey_load(const char *path, uint64_t now_ms, ocd_mailkey *k, char *err, size_t cap);
/* A new one, the one now kept as the old: 0, or -1 with why and `k` as it was. */
int  ocd_mailkey_rotate(const char *path, uint64_t now_ms, ocd_mailkey *k, char *err, size_t cap);
/* `openchimed --rotate-mail-key`: the keys in `path` rotated now, the new one's
 * id in `id`. Refused while the key before is still kept for mail central has
 * queued under it, which a second rotation would lose. 0, or -1 with why. */
int  ocd_mailkey_rotate_file(const char *path, uint64_t now_ms, char id[17], char *err, size_t cap);
/* The old one gone. */
int  ocd_mailkey_forget_old(const char *path, ocd_mailkey *k, char *err, size_t cap);
/* The private key `id` names: or NULL. */
const uint8_t *ocd_mailkey_find(const ocd_mailkey *k, const char *id);

#endif /* OCD_MAILKEY_H */
