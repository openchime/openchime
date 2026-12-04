/* The clients' few environment reads (CONFIG.md "Development mode only"), in
 * one place: the rest of the client reads none. The development inputs (OPENCHIME_DEV_*) are read only when
 * OPENCHIME_MODE=development: an ordinary client ignores them, whatever is
 * set. In the browser the page sets OPENCHIME_MODE from the daemon that served
 * it, never from its address (openchime.html). */
#ifndef OCS_ENV_H
#define OCS_ENV_H

/* A client setting every client reads: the value, or NULL when unset or
 * empty. */
const char *ocs_env(const char *name);

/* A development input (OPENCHIME_DEV_*): the value, or NULL when unset, empty,
 * or OPENCHIME_MODE is not development. */
const char *ocs_env_dev(const char *name);

/* Whether OPENCHIME_MODE is development. */
int ocs_env_is_dev(void);

/* The credential store's service name: "openchime-dev" in development mode,
 * so a fixture never reads or writes the person's own saved sign-ins;
 * "openchime" otherwise. */
const char *ocs_env_secret_service(void);

#endif
