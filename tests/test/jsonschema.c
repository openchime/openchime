/* The API description's schema checker (libs/octext/src/oct/jsonschema.c):
 * each keyword it knows, accepting and refusing; `$ref` as a JSON pointer,
 * and a cycle of them refused; where a document fails, said; and a schema
 * using a keyword it does not know, refused before anything is checked. */

#include "oct/jsonschema.h"
#include "check.h"

#include <string.h>

/* `doc` checked against the schema at `ptr` in `schema`: 0 or -1, and `err`. */
static int run(const char *schema, const char *ptr, const char *doc, oct_jsonschema_err *err) {
    oct_json s = { 0 }, d = { 0 };
    int rc = -1;
    if (oct_json_parse(&s, schema, strlen(schema)) == 0 && oct_json_parse(&d, doc, strlen(doc)) == 0) {
        int at = oct_jsonschema_ref(&s, ptr, strlen(ptr));
        rc = at < 0 ? -2 : oct_jsonschema_check(&s, at, &d, 0, err);
    }
    oct_json_free(&s);
    oct_json_free(&d);
    return rc;
}

static int ok(const char *schema, const char *doc) {
    oct_jsonschema_err e;
    return run(schema, "#", doc, &e) == 0;
}

static int supported(const char *schema, oct_jsonschema_err *err) {
    oct_json s = { 0 };
    int rc = oct_json_parse(&s, schema, strlen(schema)) == 0 ? oct_jsonschema_supported(&s, 0, err) : -2;
    oct_json_free(&s);
    return rc;
}

static void test_types(void) {
    CHECK(ok("{\"type\":\"string\"}", "\"a\""));
    CHECK(!ok("{\"type\":\"string\"}", "1"));
    CHECK(ok("{\"type\":\"integer\"}", "42"));
    CHECK(!ok("{\"type\":\"integer\"}", "4.2"));
    CHECK(!ok("{\"type\":\"integer\"}", "1e3"));
    CHECK(ok("{\"type\":\"number\"}", "4.2"));
    CHECK(ok("{\"type\":\"number\"}", "42"));          /* an integer is a number */
    CHECK(ok("{\"type\":\"boolean\"}", "false"));
    CHECK(!ok("{\"type\":\"boolean\"}", "\"true\""));
    CHECK(ok("{\"type\":\"null\"}", "null"));
    CHECK(ok("{\"type\":\"object\"}", "{}"));
    CHECK(!ok("{\"type\":\"object\"}", "[]"));
    CHECK(ok("{\"type\":\"array\"}", "[1]"));
    CHECK(ok("{\"type\":[\"string\",\"null\"]}", "null"));
    CHECK(ok("{\"type\":[\"string\",\"null\"]}", "\"x\""));
    CHECK(!ok("{\"type\":[\"string\",\"null\"]}", "0"));
    CHECK(ok("{}", "{\"anything\":[1,2]}"));
    CHECK(ok("true", "3"));
    CHECK(!ok("false", "3"));
}

static void test_objects(void) {
    const char *s = "{\"type\":\"object\",\"required\":[\"ok\",\"ts\"],"
                    "\"properties\":{\"ok\":{\"type\":\"boolean\"},\"ts\":{\"type\":\"string\"}}}";
    CHECK(ok(s, "{\"ok\":true,\"ts\":\"1.000001\"}"));
    CHECK(ok(s, "{\"ok\":true,\"ts\":\"1.000001\",\"more\":1}"));   /* others allowed unless said */
    oct_jsonschema_err e;
    CHECK(run(s, "#", "{\"ok\":true}", &e) == -1);
    CHECK(strcmp(e.path, "") == 0 && strstr(e.why, "\"ts\" is missing"));
    CHECK(run(s, "#", "{\"ok\":1,\"ts\":\"x\"}", &e) == -1);
    CHECK(strcmp(e.path, "/ok") == 0);
    const char *closed = "{\"type\":\"object\",\"properties\":{\"a\":{}},\"additionalProperties\":false}";
    CHECK(ok(closed, "{\"a\":1}"));
    CHECK(run(closed, "#", "{\"a\":1,\"b\":2}", &e) == -1);
    CHECK(strcmp(e.path, "/b") == 0);
    const char *map = "{\"type\":\"object\",\"additionalProperties\":{\"type\":\"integer\"}}";
    CHECK(ok(map, "{\"x\":1,\"y\":2}"));
    CHECK(run(map, "#", "{\"x\":1,\"y\":\"2\"}", &e) == -1);
    CHECK(strcmp(e.path, "/y") == 0);
}

static void test_arrays_and_values(void) {
    const char *s = "{\"type\":\"array\",\"items\":{\"type\":\"object\",\"required\":[\"id\"]}}";
    CHECK(ok(s, "[{\"id\":1},{\"id\":2}]"));
    oct_jsonschema_err e;
    CHECK(run(s, "#", "[{\"id\":1},{}]", &e) == -1);
    CHECK(strcmp(e.path, "/1") == 0);
    CHECK(ok("{\"enum\":[\"a\",\"b\",3]}", "\"b\""));
    CHECK(ok("{\"enum\":[\"a\",\"b\",3]}", "3"));
    CHECK(!ok("{\"enum\":[\"a\",\"b\",3]}", "\"c\""));
    CHECK(ok("{\"const\":{\"x\":[1,2],\"y\":true}}", "{\"y\":true,\"x\":[1,2]}"));   /* keys in any order */
    CHECK(!ok("{\"const\":{\"x\":[1,2]}}", "{\"x\":[2,1]}"));
    CHECK(!ok("{\"const\":true}", "false"));
}

static void test_one_of(void) {
    const char *s = "{\"oneOf\":[{\"type\":\"object\",\"required\":[\"text\"]},"
                    "{\"type\":\"object\",\"required\":[\"blocks\"]}]}";
    CHECK(ok(s, "{\"text\":\"a\"}"));
    CHECK(ok(s, "{\"blocks\":[]}"));
    CHECK(!ok(s, "{\"text\":\"a\",\"blocks\":[]}"));   /* both: not exactly one */
    oct_jsonschema_err e;
    CHECK(run(s, "#", "{}", &e) == -1);
    CHECK(strstr(e.why, "missing") != NULL);          /* the first alternative's reason */
}

static void test_refs(void) {
    const char *doc = "{\"components\":{\"schemas\":{"
                      "\"User\":{\"type\":\"object\",\"required\":[\"id\"],\"properties\":{\"id\":{\"type\":\"string\"}}},"
                      "\"a/b\":{\"type\":\"integer\"},"
                      "\"Tree\":{\"type\":\"object\",\"properties\":{\"kids\":{\"type\":\"array\",\"items\":{\"$ref\":\"#/components/schemas/Tree\"}}}},"
                      "\"Loop1\":{\"$ref\":\"#/components/schemas/Loop2\"},"
                      "\"Loop2\":{\"$ref\":\"#/components/schemas/Loop1\"},"
                      "\"Users\":{\"type\":\"array\",\"items\":{\"$ref\":\"#/components/schemas/User\"}}}}}";
    oct_jsonschema_err e;
    CHECK(run(doc, "#/components/schemas/Users", "[{\"id\":\"U1\"}]", &e) == 0);
    CHECK(run(doc, "#/components/schemas/Users", "[{\"id\":1}]", &e) == -1);
    CHECK(strcmp(e.path, "/0/id") == 0);
    CHECK(run(doc, "#/components/schemas/a~1b", "7", &e) == 0);
    /* A schema that refers to itself through a value is followed as deep as
     * the value goes. */
    CHECK(run(doc, "#/components/schemas/Tree", "{\"kids\":[{\"kids\":[{\"kids\":[]}]}]}", &e) == 0);
    CHECK(run(doc, "#/components/schemas/Tree", "{\"kids\":[{\"kids\":[1]}]}", &e) == -1);
    CHECK(strcmp(e.path, "/kids/0/kids/0") == 0);
    /* A cycle of references that never reaches a schema is refused, not followed. */
    CHECK(run(doc, "#/components/schemas/Loop1", "1", &e) == -1);
    CHECK(strstr(e.why, "cycle") != NULL);
    CHECK(run(doc, "#/components/schemas/Nope", "1", &e) == -2);
    CHECK(run("{\"$ref\":\"#/nowhere\"}", "#", "1", &e) == -1);
    oct_json s = { 0 };
    CHECK(oct_json_parse(&s, doc, strlen(doc)) == 0);
    CHECK(oct_jsonschema_ref(&s, "#", 1) == 0);
    CHECK(oct_jsonschema_ref(&s, "components", 10) == -1);
    CHECK(oct_jsonschema_ref(&s, "#/components/x~2", 16) == -1);
    oct_json_free(&s);
}

static void test_supported(void) {
    oct_jsonschema_err e;
    CHECK(supported("{\"type\":\"object\",\"description\":\"a user\",\"x-openchime-note\":1,"
                    "\"required\":[\"id\"],\"properties\":{\"id\":{\"type\":\"string\",\"format\":\"id\"},"
                    "\"tags\":{\"type\":\"array\",\"items\":{\"enum\":[\"a\"]}},"
                    "\"any\":{\"oneOf\":[{\"type\":\"null\"},{\"const\":1}]}},\"additionalProperties\":false}", &e) == 0);
    CHECK(supported("{\"type\":\"string\",\"pattern\":\"^U\"}", &e) == -1);
    CHECK(strcmp(e.path, "/pattern") == 0 && strstr(e.why, "pattern"));
    CHECK(supported("{\"properties\":{\"a\":{\"anyOf\":[]}}}", &e) == -1);
    CHECK(strcmp(e.path, "/properties/a/anyOf") == 0);
    CHECK(supported("{\"type\":\"str\"}", &e) == -1);
    CHECK(supported("{\"required\":[1]}", &e) == -1);
    CHECK(supported("{\"oneOf\":[]}", &e) == -1);
    CHECK(supported("{\"enum\":[]}", &e) == -1);
    CHECK(supported("{\"$ref\":\"#/x\"}", &e) == -1);
    CHECK(supported("{\"x-a\":{\"$ref\":\"#/x-b\"},\"x-b\":{\"$ref\":\"#/x-a\"},\"$ref\":\"#/x-a\"}", &e) == -1);
    CHECK(strstr(e.why, "cycle") != NULL);
    CHECK(supported("[1]", &e) == -1);
}

static void test_large_document(void) {
    /* The description is larger than the reader's usual limit. */
    size_t n = 40000, cap = n * 4 + 8, o = 0;
    char *js = malloc(cap);
    CHECK(js != NULL);
    if (!js) return;
    js[o++] = '[';
    for (size_t i = 0; i < n; i++) { if (i) js[o++] = ','; js[o++] = '1'; }
    js[o++] = ']';
    oct_json d = { 0 };
    CHECK(oct_json_parse(&d, js, o) == -1);
    CHECK(oct_json_parse_max(&d, js, o, 65536) == 0 && d.n == (int)n + 1);
    oct_json_free(&d);
    free(js);
}

/* The reader takes one JSON value and nothing that only looks like one:
 * jsmn tokenizes these, with counts promising tokens that are not there. */
static void test_reader_refuses_non_json(void) {
    static const char *const bad[] = {
        "{\"a\"}", "{\"a\":1,\"b\"}", "[\"a\":1]", "{a:1}", "{\"a\":{\"b\"}}", "[1] [2]", "1 2", "{\"a\":1}}", "",
    };
    oct_json d;
    for (size_t k = 0; k < sizeof bad / sizeof bad[0]; k++) CHECK(oct_json_parse(&d, bad[k], strlen(bad[k])) == -1);
    static const char *const good[] = { "{}", "[]", "{\"a\":[1,{\"b\":null}],\"c\":\"d\"}", "[[[]],{}]", "true", "\"s\"" };
    for (size_t k = 0; k < sizeof good / sizeof good[0]; k++) {
        CHECK(oct_json_parse(&d, good[k], strlen(good[k])) == 0 && oct_json_well_formed(d.t, d.n) == 0);
        oct_json_free(&d);
    }
    /* Nested deeper than 256: refused, not walked. */
    char deep[600];
    memset(deep, '[', 300); memset(deep + 300, ']', 300);
    CHECK(oct_json_parse(&d, deep, sizeof deep) == -1);
}

int run_jsonschema_tests(void) {
    test_types();
    test_objects();
    test_arrays_and_values();
    test_one_of();
    test_refs();
    test_supported();
    test_large_document();
    test_reader_refuses_non_json();
    return failures;
}
