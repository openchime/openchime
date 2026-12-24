/*
 * A JSON Schema checker for the API's own description (docs/details/API.md
 * §12): the answers, events and payloads the daemon writes, held to the
 * schemas it publishes. It is not a general validator. It knows the keywords
 * those schemas use and no others -- `type`, `properties`, `required`,
 * `items`, `enum`, `const`, `oneOf`, `$ref` and `additionalProperties` -- and
 * the annotations that change nothing (`description`, `title`, `format`,
 * `default`, `examples`, `deprecated`, and any `x-` extension).
 * oct_jsonschema_supported refuses a schema that uses anything else, so a
 * schema can never say more than is checked.
 *
 * A `$ref` is a JSON pointer into the schema's own document ("#/components/
 * schemas/Message"), so a schema inside an OpenAPI or AsyncAPI document is
 * checked where it stands.
 */
#ifndef OCT_JSONSCHEMA_H
#define OCT_JSONSCHEMA_H

#include "oct/json.h"

typedef struct {
    char path[256];   /* where in the document checked: "/channel/name", "" for its root */
    char why[192];    /* what failed there, in words */
} oct_jsonschema_err;

/* The token a JSON pointer ("#/a/b", "~0" and "~1" escaped) names in `d`,
 * from its root, or -1. */
int oct_jsonschema_ref(const oct_json *d, const char *ptr, size_t len);

/* Check the value at token `vi` of `doc` against the schema at token `si` of
 * `sch`. 0, or -1 with `err` saying where and why (`err` may be NULL). */
int oct_jsonschema_check(const oct_json *sch, int si, const oct_json *doc, int vi, oct_jsonschema_err *err);

/* Whether the schema at token `si` of `sch`, and every schema beneath it,
 * uses only the keywords above, each of the right shape, and every `$ref`
 * resolves without a cycle. 0, or -1 with `err` (its path in the schema). */
int oct_jsonschema_supported(const oct_json *sch, int si, oct_jsonschema_err *err);

#endif /* OCT_JSONSCHEMA_H */
