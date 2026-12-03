/* The clients' environment reads (env.h). */
#include "ocs/env.h"

#include <stdlib.h>
#include <string.h>

const char *ocs_env(const char *name) {
    const char *v = getenv(name);
    return v && *v ? v : NULL;
}

int ocs_env_is_dev(void) {
    const char *m = ocs_env("OPENCHIME_MODE");
    return m && strcmp(m, "development") == 0;
}

const char *ocs_env_dev(const char *name) {
    return ocs_env_is_dev() ? ocs_env(name) : NULL;
}

const char *ocs_env_secret_service(void) {
    return ocs_env_is_dev() ? "openchime-dev" : "openchime";
}
