/* SCIM provisioning's protocol (ocd/scim.h): routes, request bodies, filters
 * and the JSON answers, with no database or socket. */

#include "check.h"
#include "ocd/scim.h"

#include <stdio.h>
#include <string.h>

static ocd_scim_route route(const char *method, const char *path) {
    ocd_scim_route r;
    ocd_scim_route_of(method, strlen(method), path, strlen(path), &r);
    return r;
}

static void test_routes(void) {
    CHECK(route("GET", "/scim/v2/ServiceProviderConfig").kind == OCD_SCIM_CONFIG);
    CHECK(route("GET", "/scim/v2/Schemas").kind == OCD_SCIM_SCHEMAS);
    CHECK(route("GET", "/scim/v2/ResourceTypes").kind == OCD_SCIM_RESOURCE_TYPES);
    CHECK(route("GET", "/scim/v2/Users").kind == OCD_SCIM_LIST);
    CHECK(route("POST", "/scim/v2/Users").kind == OCD_SCIM_CREATE);
    ocd_scim_route r = route("GET", "/scim/v2/Users/42");
    CHECK(r.kind == OCD_SCIM_GET && r.id == 42);
    CHECK(route("PUT", "/scim/v2/Users/42").kind == OCD_SCIM_REPLACE);
    CHECK(route("PATCH", "/scim/v2/Users/42").kind == OCD_SCIM_PATCH);
    CHECK(route("DELETE", "/scim/v2/Users/42").kind == OCD_SCIM_DELETE);
    /* Not served: 501. Not SCIM: 404. An id of another shape: no such user. */
    CHECK(route("GET", "/scim/v2/Groups").kind == OCD_SCIM_UNSUPPORTED);
    CHECK(route("POST", "/scim/v2/Bulk").kind == OCD_SCIM_UNSUPPORTED);
    CHECK(route("DELETE", "/scim/v2/Users").kind == OCD_SCIM_UNSUPPORTED);
    CHECK(route("POST", "/scim/v2/Users/42").kind == OCD_SCIM_UNSUPPORTED);
    CHECK(route("GET", "/scim/v1/Users").kind == OCD_SCIM_NOT_FOUND);
    r = route("PATCH", "/scim/v2/Users/not-a-number");
    CHECK(r.kind == OCD_SCIM_GET && r.id == 0);
}

static void test_list_query(void) {
    ocd_scim_route r = route("GET", "/scim/v2/Users?filter=userName%20eq%20%22Ada%40example.com%22&startIndex=3&count=500");
    CHECK(r.kind == OCD_SCIM_LIST && r.filter == OCD_SCIM_FILTER_USERNAME && !strcmp(r.filter_value, "Ada@example.com"));
    CHECK(r.start_index == 3 && r.count == OCD_SCIM_PAGE_MAX);              /* a page is at most 100 */
    r = route("GET", "/scim/v2/Users?filter=externalId+eq+%22abc-1%22");
    CHECK(r.filter == OCD_SCIM_FILTER_EXTERNAL_ID && !strcmp(r.filter_value, "abc-1"));
    r = route("GET", "/scim/v2/Users?filter=USERNAME%20EQ%20%22x%40y.z%22");  /* names and operators in any case */
    CHECK(r.filter == OCD_SCIM_FILTER_USERNAME);
    CHECK(route("GET", "/scim/v2/Users?filter=userName%20co%20%22a%22").filter == -1);
    CHECK(route("GET", "/scim/v2/Users?filter=title%20eq%20%22a%22").filter == -1);
    CHECK(route("GET", "/scim/v2/Users?filter=userName%20eq%20%22a").filter == -1);
    r = route("GET", "/scim/v2/Users?startIndex=0&count=-4");
    CHECK(r.start_index == 1 && r.count == 0 && r.filter == OCD_SCIM_FILTER_NONE);
}

static int parse(const char *body, int patch, ocd_scim_user *u) {
    char why[128];
    return ocd_scim_parse_user(body, strlen(body), patch, u, why, sizeof why);
}

static void test_bodies(void) {
    ocd_scim_user u;
    /* Okta's create: userName, name parts, emails, active. */
    CHECK(parse("{\"schemas\":[\"urn:ietf:params:scim:schemas:core:2.0:User\"],\"userName\":\"Ada@Example.com\","
                "\"name\":{\"givenName\":\"Ada\",\"familyName\":\"Lovelace\"},\"emails\":[{\"primary\":true,"
                "\"value\":\"ada@example.com\",\"type\":\"work\"}],\"active\":true,\"externalId\":\"00u1\"}", 0, &u) == 0);
    CHECK(!strcmp(u.user_name, "ada@example.com") && !strcmp(u.display_name, "Ada Lovelace") && u.has_active && u.active &&
          !strcmp(u.external_id, "00u1"));
    /* A userName that is no address: the primary email is the address. */
    CHECK(parse("{\"userName\":\"ada\",\"emails\":[{\"value\":\"other@example.com\"},"
                "{\"value\":\"ada@example.com\",\"primary\":true}],\"displayName\":\"Ada\"}", 0, &u) == 0);
    CHECK(!strcmp(u.user_name, "ada@example.com") && !strcmp(u.display_name, "Ada"));
    /* Refused: no userName, no address at all, a wrong type, not JSON. */
    CHECK(parse("{\"displayName\":\"x\"}", 0, &u) != 0);
    CHECK(parse("{\"userName\":\"nobody\"}", 0, &u) != 0);
    CHECK(parse("{\"userName\":\"a@b.c\",\"active\":\"perhaps\"}", 0, &u) != 0);
    CHECK(parse("{\"userName\":", 0, &u) != 0);
    CHECK(parse("[]", 0, &u) != 0);
    /* Azure's PATCH: a path, and "False" as a string. */
    CHECK(parse("{\"schemas\":[\"urn:ietf:params:scim:api:messages:2.0:PatchOp\"],\"Operations\":["
                "{\"op\":\"Replace\",\"path\":\"active\",\"value\":\"False\"},"
                "{\"op\":\"replace\",\"path\":\"displayName\",\"value\":\"Ada L.\"},"
                "{\"op\":\"add\",\"path\":\"title\",\"value\":\"Countess\"}]}", 1, &u) == 0);
    CHECK(u.has_active && !u.active && u.has_display_name && !strcmp(u.display_name, "Ada L.") && !u.has_user_name);
    /* Okta's PATCH: no path, a value object. */
    CHECK(parse("{\"Operations\":[{\"op\":\"replace\",\"value\":{\"active\":true}}]}", 1, &u) == 0);
    CHECK(u.has_active && u.active && !u.has_display_name);
    CHECK(parse("{\"Operations\":[{\"op\":\"remove\",\"path\":\"externalId\"}]}", 1, &u) == 0 && u.has_external_id &&
          !u.external_id[0]);
    CHECK(parse("{\"Operations\":[{\"op\":\"remove\",\"path\":\"active\"}]}", 1, &u) != 0);
    CHECK(parse("{\"Operations\":[{\"op\":\"move\",\"path\":\"active\",\"value\":true}]}", 1, &u) != 0);
    CHECK(parse("{\"Operations\":[{\"op\":\"replace\",\"path\":\"userName\",\"value\":\"nope\"}]}", 1, &u) != 0);
    CHECK(parse("{\"op\":\"replace\"}", 1, &u) != 0);
}

static void test_answers(void) {
    ocd_scim_buf b = { 0 };
    ocd_scim_row u = { 7, "ada@example.com", "Ada \"the\" Countess", "ada@example.com", "00u1", 1, 0 };
    ocd_scim_user_json(&b, &u);
    CHECK(!b.failed && strstr(b.p, "\"id\":\"7\"") && strstr(b.p, "\"userName\":\"ada@example.com\"") &&
          strstr(b.p, "\"displayName\":\"Ada \\\"the\\\" Countess\"") && strstr(b.p, "\"active\":true") &&
          strstr(b.p, "\"externalId\":\"00u1\"") && strstr(b.p, "\"location\":\"/scim/v2/Users/7\"") &&
          strstr(b.p, "\"created\":\"1970-01-01T00:00:00Z\""));
    ocd_scim_buf_free(&b);
    ocd_scim_list_begin(&b, 12, 3, 2);
    ocd_scim_list_item(&b, &u, 1);
    ocd_scim_list_item(&b, &u, 0);
    ocd_scim_list_end(&b);
    CHECK(!b.failed && strstr(b.p, "\"totalResults\":12") && strstr(b.p, "\"startIndex\":3") &&
          strstr(b.p, "\"itemsPerPage\":2") && strstr(b.p, "}},{\"schemas\"") && b.p[b.len - 1] == '}');
    ocd_scim_buf_free(&b);
    ocd_scim_error_json(&b, 409, "uniqueness", "that address is already a member");
    CHECK(!b.failed && strstr(b.p, "\"status\":\"409\"") && strstr(b.p, "\"scimType\":\"uniqueness\""));
    ocd_scim_buf_free(&b);
    ocd_scim_static_json(&b, OCD_SCIM_CONFIG);
    CHECK(!b.failed && strstr(b.p, "\"patch\":{\"supported\":true}") && strstr(b.p, "\"bulk\":{\"supported\":false"));
    ocd_scim_buf_free(&b);
}

int run_scim_tests(void) {
    int before = failures;
    test_routes();
    test_list_query();
    test_bodies();
    test_answers();
    printf("test_scim: routes, a list's filter and paging, request bodies from two providers, the answers\n");
    return failures - before;
}
