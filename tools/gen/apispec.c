/* build/apispec: the Pulse API's description (docs/details/API.md §12), from
 * the method table and the schemas the daemon is built with.
 *
 *   build/apispec openapi  [version]   openapi.json, OpenAPI 3.1
 *   build/apispec asyncapi [version]   asyncapi.json, AsyncAPI 3.0
 *
 * The document is written to standard output only when it is well-formed:
 * it parses, every schema in it uses only what the validator checks
 * (oct/jsonschema.h), and every $ref names something. Built by `make
 * build/apispec`; `make dist PART=api-spec` runs it for the release. */

#include "ocd/webapi.h"
#include "oct/json.h"
#include "oct/jsonschema.h"

#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3 || (strcmp(argv[1], "openapi") && strcmp(argv[1], "asyncapi"))) {
        fprintf(stderr, "usage: apispec openapi|asyncapi [version]\n");
        return 2;
    }
    const char *version = argc == 3 ? argv[2] : "dev";
    ocd_mcp_buf b = { 0 };
    int rc = !strcmp(argv[1], "openapi") ? ocd_webapi_openapi(&b, version) : ocd_webapi_asyncapi(&b, version);
    oct_json d;
    if (rc != 0 || oct_json_parse_max(&d, b.p, b.len, 1 << 20) != 0) {
        fprintf(stderr, "apispec: %s does not parse\n", argv[1]);
        ocd_mcp_buf_free(&b);
        return 1;
    }
    int comp = oct_json_get(&d, 0, "components");
    int schemas = comp >= 0 ? oct_json_get(&d, comp, "schemas") : -1;
    oct_jsonschema_err err = { "/", "no schemas" };
    int bad = schemas < 0 || d.t[schemas].type != JSMN_OBJECT;
    char name[128] = "";
    for (int k = 0, i = schemas + 1; !bad && k < d.t[schemas].size; k++) {
        (void)oct_json_str(&d, i, name, sizeof name);
        bad = oct_jsonschema_supported(&d, i + 1, &err) != 0;
        i = oct_json_skip(&d, i + 1);
    }
    if (bad) {
        fprintf(stderr, "apispec: %s: schema %s: %s at %s\n", argv[1], name, err.why, err.path);
        oct_json_free(&d);
        ocd_mcp_buf_free(&b);
        return 1;
    }
    oct_json_free(&d);
    fwrite(b.p, 1, b.len, stdout);
    fputc('\n', stdout);
    ocd_mcp_buf_free(&b);
    return fflush(stdout) == 0 ? 0 : 1;
}
