/* What the parts of workspaces share and nothing else uses (STRUCTURE.md §4). */
#ifndef OCG_WORKSPACES_PRIV_H
#define OCG_WORKSPACES_PRIV_H

#include "ocg/workspaces.h"

/* The certificate question on screen (OCG_CONF_CERT_TRUST), and what it is about:
 * a connection that met the certificate, or a sign-in's probe that did -- which
 * files the trust under the workspace's key and runs its step again. Kept beside
 * the question because the question answers on a later click. */
enum { OCG_TRUST_NONE = 0, OCG_TRUST_SUBMIT, OCG_TRUST_KNOWN };

/* A workspace just signed in to with Remember me: its book entry takes the
 * account's name once the roster lists it (remember_tick). */
extern char  ocg_workspaces_remember_ws[256];
extern uint64_t ocg_workspaces_si_started;

/* What the person trusted for workspace `key`, kept with its credential. */
int ocg_workspaces_trust_load(const char *key, unsigned char fp[32]);
/* Record a workspace in the book so the next launch can reconnect to it. A NULL
 * username preserves the stored one (a silent reconnect carries no credential). */
void ocg_workspaces_remember_workspace(const char *ws, const char *user);

#endif /* OCG_WORKSPACES_PRIV_H */
