/* Socket Mode's bookkeeping (libs/openchimed/src/ocd/appsocket.c,
 * docs/details/APPS.md §5.3): single-use addresses, hello, envelopes and their
 * acknowledgements, those never acknowledged, and what a dropped connection
 * had in flight. */

#include "ocd/appsocket.h"
#include "check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint64_t T0 = 1800000000000ull;

static void path_of(const char *ticket, char *out, size_t cap) {
    snprintf(out, cap, "%s?ticket=%s", OCD_APPSOCK_PATH, ticket);
}

/* An address is good once, for its install, until it runs out. */
static void test_tickets(void) {
    ocd_appsock *s = ocd_appsock_new();
    CHECK(s != NULL);
    if (!s) return;
    char t1[OCD_APPSOCK_TICKET_LEN + 1], t2[OCD_APPSOCK_TICKET_LEN + 1], path[200];
    CHECK(ocd_appsock_ticket(s, 7, T0, t1) == 0 && strlen(t1) == OCD_APPSOCK_TICKET_LEN);
    CHECK(ocd_appsock_ticket(s, 8, T0, t2) == 0 && strcmp(t1, t2) != 0);
    path_of(t1, path, sizeof path);
    CHECK(ocd_appsock_redeem(s, path, strlen(path), T0 + 10) == 7);
    CHECK(ocd_appsock_redeem(s, path, strlen(path), T0 + 20) == 0);                     /* used */
    path_of(t2, path, sizeof path);
    CHECK(ocd_appsock_redeem(s, path, strlen(path), T0 + OCD_APPSOCK_TICKET_MS) == 0);  /* late */
    CHECK(ocd_appsock_redeem(s, path, strlen(path), T0) == 0);                          /* and gone */
    char made_up[OCD_APPSOCK_TICKET_LEN + 1];
    memset(made_up, 'a', OCD_APPSOCK_TICKET_LEN);
    made_up[OCD_APPSOCK_TICKET_LEN] = '\0';
    path_of(made_up, path, sizeof path);
    CHECK(ocd_appsock_redeem(s, path, strlen(path), T0) == 0);
    CHECK(ocd_appsock_redeem(s, OCD_APPSOCK_PATH, strlen(OCD_APPSOCK_PATH), T0) == 0);
    /* Among other parameters, and only whole. */
    CHECK(ocd_appsock_ticket(s, 9, T0, t1) == 0);
    snprintf(path, sizeof path, "%s?x=1&ticket=%.*s", OCD_APPSOCK_PATH, (int)OCD_APPSOCK_TICKET_LEN - 1, t1);
    CHECK(ocd_appsock_redeem(s, path, strlen(path), T0) == 0);
    snprintf(path, sizeof path, "%s?x=1&ticket=%s&debug_reconnects=true", OCD_APPSOCK_PATH, t1);
    CHECK(ocd_appsock_redeem(s, path, strlen(path), T0) == 9);
    ocd_appsock_free(s);
}

/* Connections: an install's first is told it is the only one; no more than
 * the limit; hello names the app and how many it holds. */
static void test_connections(void) {
    ocd_appsock *s = ocd_appsock_new();
    if (!s) return;
    int first = -1;
    CHECK(ocd_appsock_attach(s, 100, 7, &first) == 0 && first == 1);
    CHECK(ocd_appsock_attach(s, 101, 7, &first) == 0 && first == 0);
    CHECK(ocd_appsock_attach(s, 101, 7, &first) == -1);                  /* the same one twice */
    CHECK(ocd_appsock_install_of(s, 101) == 7 && ocd_appsock_install_of(s, 999) == 0);
    ocd_mcp_buf b = { 0 };
    ocd_appsock_hello(s, 7, &b);
    CHECK(b.p && strcmp(b.p, "{\"type\":\"hello\",\"num_connections\":2,\"debug_info\":{\"host\":\"openchimed\"},"
                              "\"connection_info\":{\"app_id\":\"A7\"}}") == 0);
    ocd_mcp_buf_free(&b);
    for (uint64_t c = 102; c < 100 + OCD_APPSOCK_PER_APP; c++) CHECK(ocd_appsock_attach(s, c, 7, NULL) == 0);
    CHECK(ocd_appsock_count(s, 7) == OCD_APPSOCK_PER_APP);
    CHECK(ocd_appsock_attach(s, 200, 7, NULL) == -1);
    CHECK(ocd_appsock_attach(s, 201, 8, &first) == 0 && first == 1);
    uint64_t inst[4];
    CHECK(ocd_appsock_installs(s, inst, 4) == 2);
    ocd_appsock_done d[4];
    CHECK(ocd_appsock_detach(s, 201, d, 4) == 0 && ocd_appsock_count(s, 8) == 0);
    CHECK(ocd_appsock_installs(s, inst, 4) == 1 && inst[0] == 7);
    ocd_appsock_disconnect("link_disabled", &b);
    CHECK(b.p && strcmp(b.p, "{\"type\":\"disconnect\",\"reason\":\"link_disabled\",\"debug_info\":{\"host\":\"openchimed\"}}") == 0);
    ocd_mcp_buf_free(&b);
    ocd_appsock_free(s);
}

/* The envelope_id of an envelope just made. */
static void envelope_id(const ocd_mcp_buf *b, char *out, size_t cap) {
    out[0] = '\0';
    const char *p = b->p ? strstr(b->p, "\"envelope_id\":\"") : NULL;
    if (p) snprintf(out, cap, "%.36s", p + 15);
}

/* Envelopes: their shape; each done when acknowledged, its response payload
 * kept; one not acknowledged in time, a timeout; what a dropped connection
 * had in flight, lost to it; room shared across an install's connections. */
static void test_envelopes(void) {
    ocd_appsock *s = ocd_appsock_new();
    if (!s) return;
    CHECK(ocd_appsock_attach(s, 100, 7, NULL) == 0 && ocd_appsock_attach(s, 101, 7, NULL) == 0);
    CHECK(ocd_appsock_room(s, 7) == 2 * OCD_APPSOCK_INFLIGHT);
    const char *ev = "{\"type\":\"event_callback\",\"event_id\":\"Ev1\"}";
    ocd_mcp_buf b = { 0 };
    char id1[40], id2[40], id3[40];
    CHECK(ocd_appsock_envelope(s, 100, 51, "events_api", ev, 0, 0, "", T0, &b) == 0);
    envelope_id(&b, id1, sizeof id1);
    char want[400];
    snprintf(want, sizeof want, "{\"envelope_id\":\"%s\",\"payload\":%s,\"type\":\"events_api\","
             "\"accepts_response_payload\":false,\"retry_attempt\":0,\"retry_reason\":\"\"}", id1, ev);
    CHECK(strlen(id1) == 36 && id1[14] == '4' && b.p && strcmp(b.p, want) == 0);
    ocd_mcp_buf_free(&b);
    CHECK(ocd_appsock_envelope(s, 100, 52, "slash_commands", "{\"command\":\"/standup\"}", 1, 2, "http_timeout", T0, &b) == 0);
    envelope_id(&b, id2, sizeof id2);
    CHECK(strcmp(id1, id2) != 0 && strstr(b.p, "\"accepts_response_payload\":true,\"retry_attempt\":2,\"retry_reason\":\"http_timeout\"}"));
    ocd_mcp_buf_free(&b);
    CHECK(ocd_appsock_pick(s, 7) == 101);                     /* the emptier connection */
    CHECK(ocd_appsock_envelope(s, 101, 53, "events_api", ev, 0, 0, "", T0 + 1000, &b) == 0);
    envelope_id(&b, id3, sizeof id3);
    ocd_mcp_buf_free(&b);
    CHECK(ocd_appsock_room(s, 7) == 2 * OCD_APPSOCK_INFLIGHT - 3);

    /* Acknowledged, with a response; on another connection it is no match. */
    ocd_appsock_done d;
    char msg[300];
    snprintf(msg, sizeof msg, "{\"envelope_id\":\"%s\",\"payload\":{\"text\":\"ok\"}}", id2);
    CHECK(ocd_appsock_message(s, 101, msg, strlen(msg), &d) == 0);
    CHECK(ocd_appsock_message(s, 100, msg, strlen(msg), &d) == 1 && d.ok && d.delivery == 52 && d.conn == 100 &&
          d.payload && strcmp(d.payload, "{\"text\":\"ok\"}") == 0);
    free(d.payload);
    CHECK(ocd_appsock_message(s, 100, msg, strlen(msg), &d) == 0);           /* once */
    CHECK(ocd_appsock_message(s, 100, "{\"type\":\"ping\"}", 15, &d) == -1);  /* not an acknowledgement */
    CHECK(ocd_appsock_message(s, 100, "not json", 8, &d) == -1);

    /* Three seconds on, the first is late; the third not yet. */
    ocd_appsock_done late[4];
    CHECK(ocd_appsock_expired(s, T0 + OCD_APPSOCK_ACK_MS - 1, late, 4) == 0);
    CHECK(ocd_appsock_expired(s, T0 + OCD_APPSOCK_ACK_MS, late, 4) == 1 && late[0].delivery == 51 && !late[0].ok &&
          strcmp(late[0].reason, "timeout") == 0);
    snprintf(msg, sizeof msg, "{\"envelope_id\":\"%s\"}", id1);
    CHECK(ocd_appsock_message(s, 100, msg, strlen(msg), &d) == 0);           /* too late to count */
    /* The third's connection drops: it is lost to it. */
    CHECK(ocd_appsock_detach(s, 101, late, 4) == 1 && late[0].delivery == 53 && !late[0].ok &&
          strcmp(late[0].reason, "connection_closed") == 0);
    CHECK(ocd_appsock_expired(s, T0 + 10 * OCD_APPSOCK_ACK_MS, late, 4) == 0);

    /* A full connection takes no more. */
    for (unsigned i = 0; i < OCD_APPSOCK_INFLIGHT; i++) {
        CHECK(ocd_appsock_envelope(s, 100, 100 + i, "events_api", ev, 0, 0, "", T0, &b) == 0);
        ocd_mcp_buf_free(&b);
    }
    CHECK(ocd_appsock_pick(s, 7) == 0 && ocd_appsock_room(s, 7) == 0);
    CHECK(ocd_appsock_envelope(s, 100, 999, "events_api", ev, 0, 0, "", T0, &b) == -1);
    ocd_mcp_buf_free(&b);
    ocd_appsock_free(s);
}

/* An external select's block_suggestion: sent as interactive, accepting a
 * payload; the app's options come back with its acknowledgement. */
static void test_options(void) {
    ocd_appsock *s = ocd_appsock_new();
    if (!s) return;
    CHECK(ocd_appsock_attach(s, 100, 7, NULL) == 0);
    static const char PL[] = "{\"type\":\"block_suggestion\",\"action_id\":\"fruit\",\"value\":\"ap\"}";
    ocd_mcp_buf b = { 0 };
    char id[40];
    CHECK(ocd_appsock_envelope(s, 100, 61, "interactive", PL, 1, 0, "", T0, &b) == 0);
    envelope_id(&b, id, sizeof id);
    CHECK(b.p && strstr(b.p, "\"type\":\"interactive\"") && strstr(b.p, "\"accepts_response_payload\":true") &&
          strstr(b.p, "\"payload\":{\"type\":\"block_suggestion\""));
    ocd_mcp_buf_free(&b);
    static const char OPTS[] = "{\"option_groups\":[{\"label\":{\"type\":\"plain_text\",\"text\":\"G\"},\"options\":[]}]}";
    char msg[400];
    snprintf(msg, sizeof msg, "{\"envelope_id\":\"%s\",\"payload\":%s}", id, OPTS);
    ocd_appsock_done d;
    CHECK(ocd_appsock_message(s, 100, msg, strlen(msg), &d) == 1 && d.ok && d.delivery == 61 && d.payload && !strcmp(d.payload, OPTS));
    free(d.payload);
    ocd_appsock_free(s);
}

int run_appsocket_tests(void) {
    test_tickets();
    test_connections();
    test_envelopes();
    test_options();
    return failures;
}
