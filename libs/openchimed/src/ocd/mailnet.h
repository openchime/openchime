/*
 * A connection to the operator's mail server, for submission (email.smtp.h) and
 * for reading a mailbox: TLS from the start or begun on it, its
 * certificate checked against the daemon's roots. A table, so a test stands in
 * for the network and its TLS.
 */
#ifndef OCD_MAILNET_H
#define OCD_MAILNET_H

#include <stddef.h>

typedef struct {
    void *(*dial)(void *ctx, const char *host, int port, int tls, char *err, size_t cap);   /* NULL with why */
    int   (*starttls)(void *conn, const char *host, char *err, size_t cap);                 /* 0, or -1 */
    long  (*read)(void *conn, char *buf, size_t cap);                                       /* bytes, 0 closed, -1 */
    int   (*write)(void *conn, const char *buf, size_t len);                                /* 0, or -1 */
    int   (*wait)(void *conn, int ms);                                                      /* 1 something to read, 0 not yet, -1 */
    void  (*close)(void *conn);
    void   *ctx;
} ocd_mail_net;
extern const ocd_mail_net ocd_mail_net_tcp;

#endif /* OCD_MAILNET_H */
