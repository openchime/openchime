/*
 * The key central encrypts a workspace's mail to (mailkey.h). The file is "OCMK1",
 * when the key was made (8 bytes, big-endian), it, and the one before it or zeros.
 */

#include "ocd/mailkey.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ocd/auth.h"           /* ocd_sha256 */
#include "ocx/hpke.h"

#define FILE_LEN (5 + 8 + 32 + 32)

static int name_of(const uint8_t sk[32], uint8_t pk[32], char id[17]) {
    uint8_t h[32];
    if (ocx_x25519_public(sk, pk) != 0 || ocd_sha256(pk, 32, h) != 0) return -1;
    for (int i = 0; i < 8; i++) snprintf(id + 2 * i, 3, "%02x", h[i]);
    return 0;
}

static int write_file(const char *path, const ocd_mailkey *k, char *err, size_t cap) {
    uint8_t f[FILE_LEN];
    char tmp[1200];
    int rc = -1;
    memcpy(f, "OCMK1", 5);
    for (int i = 0; i < 8; i++) f[5 + i] = (uint8_t)(k->made_ms >> (56 - 8 * i));
    memcpy(f + 13, k->sk, 32);
    memcpy(f + 45, k->old_sk, 32);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        rc = write(fd, f, sizeof f) == (ssize_t)sizeof f && fsync(fd) == 0 ? 0 : -1;
        if (close(fd) != 0 || rc != 0 || rename(tmp, path) != 0) { unlink(tmp); rc = -1; }
    }
    ocx_e2e_wipe(f, sizeof f);
    if (rc) snprintf(err, cap, "could not write %s", path);
    return rc;
}

int ocd_mailkey_load(const char *path, uint64_t now_ms, ocd_mailkey *k, char *err, size_t cap) {
    uint8_t f[FILE_LEN + 1], none[32] = { 0 }, pk[32];
    memset(k, 0, sizeof *k);
    int fd = open(path, O_RDONLY);
    if (fd < 0 && errno == ENOENT) {
        k->made_ms = now_ms;
        if (ocx_x25519_keypair(k->sk, pk) != 0 || name_of(k->sk, k->pk, k->id) != 0) { snprintf(err, cap, "could not make a mail key"); return -1; }
        return write_file(path, k, err, cap);
    }
    ssize_t n = fd >= 0 ? read(fd, f, sizeof f) : -1;
    if (fd >= 0) close(fd);
    if (n != FILE_LEN || memcmp(f, "OCMK1", 5) != 0) { snprintf(err, cap, "%s is not a mail key", path); return -1; }
    for (int i = 0; i < 8; i++) k->made_ms = k->made_ms << 8 | f[5 + i];
    memcpy(k->sk, f + 13, 32);
    memcpy(k->old_sk, f + 45, 32);
    ocx_e2e_wipe(f, sizeof f);
    int bad = name_of(k->sk, k->pk, k->id);
    if (!bad && memcmp(k->old_sk, none, 32) != 0) bad = name_of(k->old_sk, pk, k->old_id);
    if (bad) snprintf(err, cap, "%s is not a mail key", path);
    return bad ? -1 : 0;
}

int ocd_mailkey_rotate(const char *path, uint64_t now_ms, ocd_mailkey *k, char *err, size_t cap) {
    ocd_mailkey n = { .made_ms = now_ms };
    uint8_t pk[32];
    if (ocx_x25519_keypair(n.sk, pk) != 0 || name_of(n.sk, n.pk, n.id) != 0) { snprintf(err, cap, "could not make a mail key"); return -1; }
    memcpy(n.old_sk, k->sk, 32);
    memcpy(n.old_id, k->id, sizeof n.old_id);
    if (write_file(path, &n, err, cap) != 0) return -1;
    *k = n;
    ocx_e2e_wipe(&n, sizeof n);
    return 0;
}

int ocd_mailkey_rotate_file(const char *path, uint64_t now_ms, char id[17], char *err, size_t cap) {
    ocd_mailkey k;
    int rc = -1;
    if (ocd_mailkey_load(path, now_ms, &k, err, cap) != 0) return -1;
    if (k.old_id[0]) snprintf(err, cap, "the key before it is still kept for mail central has queued under it; rotate again once it is let go");
    else if (ocd_mailkey_rotate(path, now_ms, &k, err, cap) == 0) { memcpy(id, k.id, 17); rc = 0; }
    ocx_e2e_wipe(&k, sizeof k);
    return rc;
}

int ocd_mailkey_forget_old(const char *path, ocd_mailkey *k, char *err, size_t cap) {
    ocx_e2e_wipe(k->old_sk, 32);
    k->old_id[0] = '\0';
    return write_file(path, k, err, cap);
}

const uint8_t *ocd_mailkey_find(const ocd_mailkey *k, const char *id) {
    return strcmp(id, k->id) == 0 ? k->sk : k->old_id[0] && strcmp(id, k->old_id) == 0 ? k->old_sk : NULL;
}
