/* Unit tests for the OpenChime v1 frame codec (docs/details/PROTOCOL.md, TESTING.md
 * §2.2). Links the codec's object and exercises its public API (TESTING.md
 * §2.1), and a single CHECK macro counts failures. Built and run by `make test`; non-zero exit means failure. */

#include "ocw/protocol.h"
#include "ocw/scopes.h"
#include "check.h"

#include <string.h>

/* Scratch buffers sized for a full frame plus a max body. */
static uint8_t frame[OCW_MAX_FRAME_SIZE];
static uint8_t big[OCW_MAX_BODY_SIZE + 8];

static int slice_eq_str(ocw_slice s, const char *str) {
    size_t n = strlen(str);
    return s.len == n && (n == 0 || memcmp(s.ptr, str, n) == 0);
}

/* --- Primitive encodings (§7) ------------------------------------------- */
/* A push device token is what APNs and FCM issue, and nothing that could break
 * the JSON it is sent in (ARCH-85). */
static void test_device_token_ok(void) {
    CHECK(ocw_device_token_ok((const uint8_t *)"0a1B", 4));
    CHECK(ocw_device_token_ok((const uint8_t *)"fcm:APA91b-x_y.z", 16));
    CHECK(!ocw_device_token_ok((const uint8_t *)"", 0));
    CHECK(!ocw_device_token_ok(NULL, 3));
    CHECK(!ocw_device_token_ok((const uint8_t *)"a\"b", 3));
    CHECK(!ocw_device_token_ok((const uint8_t *)"a\\b", 3));
    CHECK(!ocw_device_token_ok((const uint8_t *)"a b", 3));
    CHECK(!ocw_device_token_ok((const uint8_t *)"a\0b", 3));
    uint8_t big[OCW_DEVICE_TOKEN_MAX];
    memset(big, 'a', sizeof big);
    CHECK(ocw_device_token_ok(big, OCW_DEVICE_TOKEN_MAX - 1));
    CHECK(!ocw_device_token_ok(big, OCW_DEVICE_TOKEN_MAX));   /* refused, never cut short */
}

static void test_primitives(void) {
    ocw_wbuf w;
    ocw_wbuf_init(&w, frame, sizeof frame);
    ocw_w_u8(&w, 0x12);
    ocw_w_u16(&w, 0x1234);
    ocw_w_u32(&w, 0x12345678u);
    ocw_w_u64(&w, 0x1122334455667788ull);
    ocw_w_str(&w, ocw_slice_str("hi"));
    ocw_w_str(&w, ocw_slice_str(""));            /* empty string is legal */
    ocw_w_lstr(&w, ocw_slice_str("longer body"));
    uint8_t idem[OCW_IDEM_SIZE];
    for (int i = 0; i < (int)OCW_IDEM_SIZE; i++) idem[i] = (uint8_t)(i + 1);
    ocw_w_idem(&w, idem);
    CHECK(!w.overflow);

    /* Big-endian on the wire: first byte of the u16 is the high byte. */
    CHECK(frame[0] == 0x12);
    CHECK(frame[1] == 0x12 && frame[2] == 0x34);

    ocw_rbuf r;
    ocw_rbuf_init(&r, frame, w.len);
    CHECK(ocw_r_u8(&r) == 0x12);
    CHECK(ocw_r_u16(&r) == 0x1234);
    CHECK(ocw_r_u32(&r) == 0x12345678u);
    CHECK(ocw_r_u64(&r) == 0x1122334455667788ull);
    CHECK(slice_eq_str(ocw_r_str(&r), "hi"));
    CHECK(slice_eq_str(ocw_r_str(&r), ""));
    CHECK(slice_eq_str(ocw_r_lstr(&r), "longer body"));
    uint8_t got[OCW_IDEM_SIZE];
    ocw_r_idem(&r, got);
    CHECK(memcmp(got, idem, OCW_IDEM_SIZE) == 0);
    CHECK(!r.underflow && r.pos == r.len);

    /* A str longer than its u16 prefix can hold overflows the frame. */
    ocw_wbuf w2;
    ocw_wbuf_init(&w2, frame, sizeof frame);
    ocw_slice toolong = { frame, 70000 };       /* ptr never read: length check fires first */
    ocw_w_str(&w2, toolong);
    CHECK(w2.overflow);
}

/* --- Full-frame round trips (§9) ---------------------------------------- */

/* Encode with `enc`, parse the frame, assert header, hand payload to caller. */
#define ROUNDTRIP(enc, expect_type, hdrvar, payloadvar)                      \
    ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);                        \
    CHECK((enc) == OCW_OK);                                                   \
    ocw_header hdrvar; ocw_rbuf payloadvar;                                     \
    CHECK(ocw_parse_frame(frame, w.len, &hdrvar, &payloadvar) == OCW_OK);      \
    CHECK(hdrvar.msg_type == (expect_type));                                 \
    CHECK((size_t)hdrvar.length + 4u == w.len)

static void test_handshake_frames(void) {
    {
        ocw_hello in = { 1, 3, ocw_slice_str("openchime-desktop/0.1 linux") };
        ROUNDTRIP(ocw_encode_hello(&w, &in), OCW_MSG_HELLO, h, p);
        /* Frozen at 1, asserted as the literal rather than via the constant:
         * the point is that this value does NOT track OCW_PROTOCOL_VERSION, and
         * an assertion written in terms of the constant would follow it. */
        CHECK(h.version == 1);
        CHECK(OCW_HANDSHAKE_VERSION == 1);
        ocw_hello out;
        CHECK(ocw_decode_hello(&p, &out) == OCW_OK);
        CHECK(out.min_version == 1 && out.max_version == 3);
        CHECK(slice_eq_str(out.client_info, "openchime-desktop/0.1 linux"));
    }
    {
        ocw_welcome in = { 2, 1751200000000ull };
        ROUNDTRIP(ocw_encode_welcome(&w, &in), OCW_MSG_WELCOME, h, p);
        CHECK(h.version == 1);   /* frozen, and independent of chosen_version */
        ocw_welcome out;
        CHECK(ocw_decode_welcome(&p, &out) == OCW_OK);
        CHECK(out.chosen_version == 2 && out.server_time == 1751200000000ull);
    }
    {
        ocw_reject in = { OCW_ERR_VERSION_TOO_OLD, ocw_slice_str("please update") };
        ROUNDTRIP(ocw_encode_reject(&w, &in), OCW_MSG_REJECT, h, p);
        /* REJECT matters most: it is the frame sent TO a peer whose version we
         * have just refused, so it is the one that must be decodable by a peer
         * that agrees with us about nothing else. */
        CHECK(h.version == 1);
        ocw_reject out;
        CHECK(ocw_decode_reject(&p, &out) == OCW_OK);
        CHECK(out.code == OCW_ERR_VERSION_TOO_OLD);
        CHECK(slice_eq_str(out.message, "please update"));
    }
}

static void test_auth_frames(void) {
    {
        /* AUTH_CHALLENGE — the sources this deployment signs people in with. */
        ocw_auth_challenge in;
        memset(&in, 0, sizeof in);
        in.n_sources = 2;
        in.sources[0] = (ocw_auth_source){ ocw_slice_str("local"), OCW_SOURCE_LOCAL, ocw_slice_str("Password") };
        in.sources[1] = (ocw_auth_source){ ocw_slice_str("relay"), OCW_SOURCE_RELAY, ocw_slice_str("Continue in your browser") };
        ROUNDTRIP(ocw_encode_auth_challenge(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUTH_CHALLENGE, h, p);
        ocw_auth_challenge out;
        CHECK(ocw_decode_auth_challenge(&p, &out) == OCW_OK);
        CHECK(out.n_sources == 2);
        CHECK(slice_eq_str(out.sources[0].id, "local") && out.sources[0].kind == OCW_SOURCE_LOCAL);
        CHECK(slice_eq_str(out.sources[1].id, "relay") && out.sources[1].kind == OCW_SOURCE_RELAY);
        CHECK(slice_eq_str(out.sources[1].label, "Continue in your browser"));
    }
    {
        /* A count past the ceiling is a malformed frame, not a truncated list. */
        ocw_auth_challenge in;
        memset(&in, 0, sizeof in);
        in.n_sources = 1;
        in.sources[0] = (ocw_auth_source){ ocw_slice_str("local"), OCW_SOURCE_LOCAL, ocw_slice_str("Password") };
        ROUNDTRIP(ocw_encode_auth_challenge(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUTH_CHALLENGE, h, p);
        frame[OCW_HEADER_SIZE] = OCW_MAX_SOURCES + 1;
        CHECK(ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK);
        ocw_auth_challenge out;
        CHECK(ocw_decode_auth_challenge(&p, &out) != OCW_OK);
    }
    {
        /* AUTH_BEGIN / AUTH_REDIRECT / AUTH_CONTINUE — a browser sign-in (AUTH.md §8.1). */
        ocw_auth_begin in = { ocw_slice_str("relay"), ocw_slice_str("http://127.0.0.1:53111/cb"),
                             ocw_slice_str("47DEQpj8HBSa-_TImW-5JCeuQeRkm5NMpJWZG3hSuFU") };
        ROUNDTRIP(ocw_encode_auth_begin(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUTH_BEGIN, h, p);
        ocw_auth_begin out;
        CHECK(ocw_decode_auth_begin(&p, &out) == OCW_OK);
        CHECK(slice_eq_str(out.source, "relay"));
        CHECK(slice_eq_str(out.redirect_uri, "http://127.0.0.1:53111/cb"));
        CHECK(out.challenge.len == 43);
    }
    {
        ocw_auth_redirect in = { ocw_slice_str("https://central.example/v1/workspace/oidc/authorize?workspace=ws_1") };
        ROUNDTRIP(ocw_encode_auth_redirect(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUTH_REDIRECT, h, p);
        ocw_auth_redirect out;
        CHECK(ocw_decode_auth_redirect(&p, &out) == OCW_OK);
        CHECK(slice_eq_str(out.authorize_url, "https://central.example/v1/workspace/oidc/authorize?workspace=ws_1"));
    }
    {   /* A device code's four frames (AUTH.md §8.11). */
        ocw_auth_device_begin in = { ocw_slice_str("local"), ocw_slice_str("47DEQpj8HBSa-_TImW-5JCeuQeRkm5NMpJWZG3hSuFU") };
        ROUNDTRIP(ocw_encode_auth_device_begin(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUTH_DEVICE_BEGIN, h, p);
        ocw_auth_device_begin out;
        CHECK(ocw_decode_auth_device_begin(&p, &out) == OCW_OK && slice_eq_str(out.source, "local") &&
              out.challenge.len == 43);
    }
    {
        ocw_auth_device in = { ocw_slice_str("dc-secret"), ocw_slice_str("WDJB-MJHT"), ocw_slice_str("/device"), 5, 600 };
        ROUNDTRIP(ocw_encode_auth_device(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUTH_DEVICE, h, p);
        ocw_auth_device out;
        CHECK(ocw_decode_auth_device(&p, &out) == OCW_OK && slice_eq_str(out.device_code, "dc-secret") &&
              slice_eq_str(out.user_code, "WDJB-MJHT") && slice_eq_str(out.verification_path, "/device") &&
              out.interval_s == 5 && out.expires_in_s == 600);
    }
    {
        ocw_auth_device_poll in = { ocw_slice_str("dc-secret") };
        ROUNDTRIP(ocw_encode_auth_device_poll(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUTH_DEVICE_POLL, h, p);
        ocw_auth_device_poll out;
        CHECK(ocw_decode_auth_device_poll(&p, &out) == OCW_OK && slice_eq_str(out.device_code, "dc-secret"));
    }
    {
        ocw_auth_device_token in = { ocw_slice_str("aaa.bbb.ccc") };
        ROUNDTRIP(ocw_encode_auth_device_token(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUTH_DEVICE_TOKEN, h, p);
        ocw_auth_device_token out;
        CHECK(ocw_decode_auth_device_token(&p, &out) == OCW_OK && slice_eq_str(out.token, "aaa.bbb.ccc"));
    }
    {
        ocw_auth_continue in = { OCW_AUTH_STEP_TOTP };
        ROUNDTRIP(ocw_encode_auth_continue(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUTH_CONTINUE, h, p);
        ocw_auth_continue out;
        CHECK(ocw_decode_auth_continue(&p, &out) == OCW_OK && out.step == OCW_AUTH_STEP_TOTP);
    }
    {
        /* AUTH: method-discriminated credential (here a page's token). */
        ocw_auth in = { OCW_AUTH_OIDC, ocw_slice_str("local"), ocw_slice_str("eyJ.the.token"),
                       ocw_slice_str("the-verifier"), ocw_slice_str("the-state") };
        ROUNDTRIP(ocw_encode_auth(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUTH, h, p);
        ocw_auth out;
        CHECK(ocw_decode_auth(&p, &out) == OCW_OK);
        CHECK(out.state.len == 9 && memcmp(out.state.ptr, "the-state", 9) == 0);   /* protocol 22 */
        CHECK(out.method == OCW_AUTH_OIDC);
        CHECK(slice_eq_str(out.credential, "eyJ.the.token"));
    }
    {
        /* AUTH_OK — carries the tenant role and a fresh 32-byte session token. */
        uint8_t token[OCW_SESSION_TOKEN_LEN];
        memset(token, 0xA5, sizeof token);
        ocw_auth_ok in = { 42, OCW_ROLE_OWNER, 1751200999000ull,
                          { token, sizeof token } };
        ROUNDTRIP(ocw_encode_auth_ok(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUTH_OK, h, p);
        ocw_auth_ok out;
        CHECK(ocw_decode_auth_ok(&p, &out) == OCW_OK);
        CHECK(out.user_id == 42 && out.role == OCW_ROLE_OWNER);
        CHECK(out.session_expiry == 1751200999000ull);
        CHECK(out.session_token.len == OCW_SESSION_TOKEN_LEN);
        CHECK(memcmp(out.session_token.ptr, token, sizeof token) == 0);
    }
    {
        /* WORKSPACE_INFO — deployment mode + user cap + (optional) name. */
        ocw_workspace_info in = { 1 /* managed */, 500, ocw_slice_str("Acme HQ"), 10, OCW_WS_MODE_DEMO,
                                 160ull * 1024 * 1024, ocw_slice_str("ws_AbC-12_xyz") };
        ROUNDTRIP(ocw_encode_workspace_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_WORKSPACE_INFO, h, p);
        ocw_workspace_info out;
        CHECK(ocw_decode_workspace_info(&p, &out) == OCW_OK);
        CHECK(out.deployment_mode == 1 && out.max_users == 500 && out.call_max == 10 && out.mode == OCW_WS_MODE_DEMO);
        CHECK(out.max_video_size == 160ull * 1024 * 1024);
        CHECK(slice_eq_str(out.workspace_name, "Acme HQ"));
        CHECK(slice_eq_str(out.audience, "ws_AbC-12_xyz"));
    }
    {
        /* WORKSPACE_INFO — empty name (client derives from the host subdomain). */
        ocw_workspace_info in = { 0, 0, ocw_slice_str(""), 0, 0, 0, ocw_slice_str("") };
        ROUNDTRIP(ocw_encode_workspace_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_WORKSPACE_INFO, h, p);
        ocw_workspace_info out;
        CHECK(ocw_decode_workspace_info(&p, &out) == OCW_OK);
        CHECK(out.deployment_mode == 0 && out.max_users == 0);
        CHECK(slice_eq_str(out.workspace_name, ""));
        CHECK(slice_eq_str(out.audience, ""));   /* not enrolled */
    }
    {
        /* WORKSPACE_ADDRESS — where a workspace that moved is now. */
        ocw_workspace_address in = { ocw_slice_str("acme-new.workspace.openchime.io") };
        ROUNDTRIP(ocw_encode_workspace_address(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_WORKSPACE_ADDRESS, h, p);
        ocw_workspace_address out;
        CHECK(ocw_decode_workspace_address(&p, &out) == OCW_OK);
        CHECK(slice_eq_str(out.address, "acme-new.workspace.openchime.io"));
    }
    {
        /* SERVER_BUILD — the daemon's build id. */
        ocw_server_build in = { ocw_slice_str("74359c0") };
        ROUNDTRIP(ocw_encode_server_build(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SERVER_BUILD, h, p);
        ocw_server_build out;
        CHECK(ocw_decode_server_build(&p, &out) == OCW_OK);
        CHECK(slice_eq_str(out.build, "74359c0"));
    }
    {
        /* LOGOUT — scope + the session token to revoke. */
        uint8_t token[OCW_SESSION_TOKEN_LEN];
        memset(token, 0x3C, sizeof token);
        ocw_logout in = { OCW_LOGOUT_THIS, { token, sizeof token } };
        ROUNDTRIP(ocw_encode_logout(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LOGOUT, h, p);
        ocw_logout out;
        CHECK(ocw_decode_logout(&p, &out) == OCW_OK);
        CHECK(out.scope == OCW_LOGOUT_THIS);
        CHECK(out.session_token.len == OCW_SESSION_TOKEN_LEN);
        CHECK(memcmp(out.session_token.ptr, token, sizeof token) == 0);
    }
    {
        /* AUDIT_QUERY — the page, and the family, actor and action it is narrowed to. */
        ocw_audit_query in = { 1760000000000ull, 50, 3, 42, ocw_slice_str("auth.failure") };
        ROUNDTRIP(ocw_encode_audit_query(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUDIT_QUERY, h, p);
        ocw_audit_query out;
        CHECK(ocw_decode_audit_query(&p, &out) == OCW_OK);
        CHECK(out.before_ms == 1760000000000ull && out.limit == 50 && out.family == 3 && out.actor_id == 42);
        CHECK(out.action.len == 12 && memcmp(out.action.ptr, "auth.failure", 12) == 0);
    }
    {
        /* AUDIT_PAGE — each entry whole, its channel included (protocol 46). */
        ocw_audit_entry in[2];
        memset(in, 0, sizeof in);
        in[0].at_ms = 1760000000001ull; in[0].actor_id = 7; in[0].target_id = 99;
        in[0].actor_name = ocw_slice_str("ann"); in[0].action = ocw_slice_str("message.delete");
        in[0].target = ocw_slice_str(""); in[0].detail = ocw_slice_str("moderator delete");
        in[0].family = 4; in[0].outcome = 1; in[0].channel_id = 12;
        in[1].at_ms = 1760000000000ull; in[1].actor_id = 7;
        in[1].actor_name = ocw_slice_str("ann"); in[1].action = ocw_slice_str("user.invite");
        in[1].target = ocw_slice_str("bob"); in[1].detail = ocw_slice_str("");
        in[1].family = 1; in[1].outcome = 1;
        ocw_audit_page pg = { 2, in };
        ROUNDTRIP(ocw_encode_audit_page(&w, OCW_PROTOCOL_VERSION, &pg), OCW_MSG_AUDIT_PAGE, h, p);
        ocw_audit_entry out[4]; uint16_t n = 0;
        CHECK(ocw_decode_audit_page(&p, out, 4, &n) == OCW_OK && n == 2);
        CHECK(out[0].channel_id == 12 && out[0].target_id == 99 && out[0].family == 4);
        CHECK(out[0].action.len == 14 && memcmp(out[0].action.ptr, "message.delete", 14) == 0);
        CHECK(out[1].channel_id == 0 && out[1].target.len == 3);
    }
    {
        ocw_audit_query any = { 0, 50, 0, 0, ocw_slice_str("") };
        ocw_audit_query out;
        ROUNDTRIP(ocw_encode_audit_query(&w, OCW_PROTOCOL_VERSION, &any), OCW_MSG_AUDIT_QUERY, h, p);
        CHECK(ocw_decode_audit_query(&p, &out) == OCW_OK && out.family == 0 && out.actor_id == 0 && out.action.len == 0);
    }
}

static void test_messaging_frames(void) {
    uint8_t idem[OCW_IDEM_SIZE];
    for (int i = 0; i < (int)OCW_IDEM_SIZE; i++) idem[i] = (uint8_t)(0xA0 + i);
    {
        ocw_send in = {0}; in.channel_id = 7; memcpy(in.idem, idem, OCW_IDEM_SIZE);
        in.body = ocw_slice_str("hello channel");
        ROUNDTRIP(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEND, h, p);
        ocw_send out = {0};
        CHECK(ocw_decode_send(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7);
        CHECK(memcmp(out.idem, idem, OCW_IDEM_SIZE) == 0);
        CHECK(slice_eq_str(out.body, "hello channel"));
        CHECK(out.src_channel == 0 && out.src_message == 0);   /* not a forward */
    }
    {
        /* SEND carrying a forward source (REQ-057), with and without the
         * optional attachment tail behind it — the tail is what the two new
         * fixed fields sit in front of, so both orders have to decode. */
        ocw_send in = {0}; in.channel_id = 7; memcpy(in.idem, idem, OCW_IDEM_SIZE);
        in.body = ocw_slice_str("worth reading");
        in.src_channel = 3; in.src_message = 909;
        ROUNDTRIP(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEND, h, p);
        ocw_send out = {0};
        CHECK(ocw_decode_send(&p, &out) == OCW_OK);
        CHECK(out.src_channel == 3 && out.src_message == 909);
        CHECK(slice_eq_str(out.body, "worth reading"));
        CHECK(out.n_attach == 0);
    }
    {
        ocw_send in = {0}; in.channel_id = 7; memcpy(in.idem, idem, OCW_IDEM_SIZE);
        in.body = ocw_slice_str("with a file");
        in.src_channel = 3; in.src_message = 909;
        in.n_attach = 1; in.attach_ids[0] = 555;
        ROUNDTRIP(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEND, h, p);
        ocw_send out = {0};
        CHECK(ocw_decode_send(&p, &out) == OCW_OK);
        CHECK(out.src_channel == 3 && out.src_message == 909);
        CHECK(out.n_attach == 1 && out.attach_ids[0] == 555);
    }
    {
        ocw_send_ack in; memcpy(in.idem, idem, OCW_IDEM_SIZE);
        in.channel_id = 7; in.message_id = 1001; in.server_time = 1751200500000ull;
        ROUNDTRIP(ocw_encode_send_ack(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEND_ACK, h, p);
        ocw_send_ack out;
        CHECK(ocw_decode_send_ack(&p, &out) == OCW_OK);
        CHECK(memcmp(out.idem, idem, OCW_IDEM_SIZE) == 0);
        CHECK(out.channel_id == 7 && out.message_id == 1001);
        CHECK(out.server_time == 1751200500000ull);
    }
    {
        ocw_broadcast in = { 1001, 7, 42, 1751200500000ull, 0, ocw_slice_str("hello channel"), 0, {{0}}, {0}, 0, 0, 0, {0}, {0} };
        ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1001 && out.channel_id == 7 && out.author_id == 42);
        CHECK(slice_eq_str(out.body, "hello channel"));
        CHECK(out.call_id == 0);
    }
    {
        /* A call's message names its call (CALLS.md §1). */
        ocw_broadcast in = { 1002, 7, 42, 1751200500000ull, OCW_MSG_KIND_CALL,
                            ocw_slice_str("alice started a call: standup"), 0, {{0}}, {0}, 0, 0, 55, {0}, {0} };
        ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK);
        CHECK(out.kind == OCW_MSG_KIND_CALL && out.call_id == 55 && slice_eq_str(out.body, "alice started a call: standup"));
    }
    {
        ocw_client_ack in = { 7, 1001 };
        ROUNDTRIP(ocw_encode_client_ack(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CLIENT_ACK, h, p);
        ocw_client_ack out;
        CHECK(ocw_decode_client_ack(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.message_id == 1001);
    }
    {
        ocw_edit in = { 7, 1001, ocw_slice_str("edited body") };
        ROUNDTRIP(ocw_encode_edit(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EDIT, h, p);
        ocw_edit out;
        CHECK(ocw_decode_edit(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.message_id == 1001);
        CHECK(slice_eq_str(out.body, "edited body"));
    }
    {
        ocw_delete in = { 7, 1001 };
        ROUNDTRIP(ocw_encode_delete(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DELETE, h, p);
        ocw_delete out;
        CHECK(ocw_decode_delete(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.message_id == 1001);
    }
    {
        ocw_msg_edited in = { 1001, 7, 42, 1751200500000ull, ocw_slice_str("edited body") };
        ROUNDTRIP(ocw_encode_msg_edited(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MSG_EDITED, h, p);
        ocw_msg_edited out;
        CHECK(ocw_decode_msg_edited(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1001 && out.channel_id == 7 && out.author_id == 42);
        CHECK(out.edited_at == 1751200500000ull);
        CHECK(slice_eq_str(out.body, "edited body"));
    }
    {
        ocw_msg_deleted in = { 1001, 7, 42, 9, 1751200500000ull };
        ROUNDTRIP(ocw_encode_msg_deleted(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MSG_DELETED, h, p);
        ocw_msg_deleted out;
        CHECK(ocw_decode_msg_deleted(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1001 && out.channel_id == 7 && out.author_id == 42);
        CHECK(out.deleted_by == 9 && out.deleted_at == 1751200500000ull);
    }
}

/* `broadcast_stored` (REQ-221): whether the send stored a broadcast mention
 * row for the message, on every frame that delivers a body a client judges
 * mentions on -- BROADCAST, MSG_RESTORED (its layout) and THREAD_REPLY. Both
 * values round trip, with and without the optional tails behind it, and with
 * a body that holds no broadcast (an edit took it out: the row is still the
 * send's); any other value is malformed. */
static void test_broadcast_stored_frames(void) {
    for (uint8_t stored = 0; stored <= 1; stored++) {
        {
            ocw_broadcast in = { 1001, 7, 42, 1751200500000ull, 0, ocw_slice_str("@channel standup"),
                                0, {{0}}, {0}, stored, 0, 0, {0}, {0} };
            ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
            ocw_broadcast out;
            CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK);
            CHECK(out.broadcast_stored == stored && out.kind == 0);
            CHECK(slice_eq_str(out.body, "@channel standup") && out.n_attach == 0 && out.author_name.len == 0);
        }
        {   /* The tail behind it: a name, so a zero attachment count first. */
            ocw_broadcast in = { 1002, 7, 42, 1751200500000ull, 0, ocw_slice_str("@here"),
                                0, {{0}}, ocw_slice_str("CI"), stored, 0, 0, {0}, {0} };
            ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
            ocw_broadcast out;
            CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK);
            CHECK(out.broadcast_stored == stored && slice_eq_str(out.body, "@here"));
            CHECK(slice_eq_str(out.author_name, "CI"));
        }
        {
            ocw_broadcast in = { 1003, 7, 42, 1000, 0, ocw_slice_str("@everyone back"), 0, {{0}}, {0}, stored, 0, 0, {0}, {0} };
            ROUNDTRIP(ocw_encode_msg_restored(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MSG_RESTORED, h, p);
            ocw_broadcast out;
            CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK);
            CHECK(out.broadcast_stored == stored && slice_eq_str(out.body, "@everyone back"));
        }
        {   /* Not tied to the body: an edit may have taken the broadcast out. */
            ocw_broadcast in = { 1005, 7, 42, 1000, 0, ocw_slice_str("standup moved"), 0, {{0}}, {0}, stored, 0, 0, {0}, {0} };
            ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
            ocw_broadcast out;
            CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK);
            CHECK(out.broadcast_stored == stored && slice_eq_str(out.body, "standup moved"));
        }
        {
            ocw_thread_reply in = { .message_id = 1004, .channel_id = 7, .parent_id = 500,
                                   .author_id = 42, .server_time = 1751200500000ull,
                                   .reply_count = 2, .participant = (uint8_t)!stored,
                                   .body = ocw_slice_str("@channel look"), .broadcast_stored = stored };
            in.n_attach = 1; in.attach[0].id = 9; in.attach[0].filename = ocw_slice_str("a.txt");
            in.attach[0].mime = ocw_slice_str("text/plain"); in.attach[0].size = 3;
            ROUNDTRIP(ocw_encode_thread_reply(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_REPLY, h, p);
            ocw_thread_reply out = {0};
            CHECK(ocw_decode_thread_reply(&p, &out) == OCW_OK);
            CHECK(out.broadcast_stored == stored && out.participant == (uint8_t)!stored);
            CHECK(slice_eq_str(out.body, "@channel look") && out.n_attach == 1 && out.attach[0].id == 9);
        }
    }
    /* A byte that is not a flag. BROADCAST's sits after four u64s and `kind`;
     * THREAD_REPLY's after five u64s, `reply_count` and `participant`. */
    {
        ocw_broadcast in = { 1, 7, 42, 1, 0, ocw_slice_str("@here"), 0, {{0}}, {0}, 1, 0, 0, {0}, {0} };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
        CHECK(frame[OCW_HEADER_SIZE + 33] == 1);
        frame[OCW_HEADER_SIZE + 33] = 2;
        ocw_header h; ocw_rbuf p; ocw_broadcast out;
        CHECK(ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK);
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_E_MALFORMED);
    }
    {
        ocw_thread_reply in = { .message_id = 1, .channel_id = 7, .parent_id = 5, .author_id = 42,
                               .server_time = 1, .reply_count = 1, .participant = 0,
                               .body = ocw_slice_str("@here"), .broadcast_stored = 1 };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_thread_reply(&w, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
        CHECK(frame[OCW_HEADER_SIZE + 45] == 1);
        frame[OCW_HEADER_SIZE + 45] = 7;
        ocw_header h; ocw_rbuf p; ocw_thread_reply out = {0};
        CHECK(ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK);
        CHECK(ocw_decode_thread_reply(&p, &out) == OCW_E_MALFORMED);
    }
}

static void test_thread_frames(void) {
    uint8_t idem[OCW_IDEM_SIZE];
    for (int i = 0; i < (int)OCW_IDEM_SIZE; i++) idem[i] = (uint8_t)(0xC0 + i);
    {
        ocw_send_reply in = {0}; in.channel_id = 7; memcpy(in.idem, idem, OCW_IDEM_SIZE);
        in.parent_id = 500; in.body = ocw_slice_str("a reply");
        in.n_attach = 1; in.attach_ids[0] = 321;   /* REQ-140 thread attachment */
        ROUNDTRIP(ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEND_REPLY, h, p);
        ocw_send_reply out = {0};
        CHECK(ocw_decode_send_reply(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.parent_id == 500);
        CHECK(memcmp(out.idem, idem, OCW_IDEM_SIZE) == 0);
        CHECK(slice_eq_str(out.body, "a reply"));
        CHECK(out.n_attach == 1 && out.attach_ids[0] == 321);
        CHECK(out.also_channel == 0);
    }
    /* Also to the channel (REQ-062): SEND_REPLY's flag, THREAD_REPLY's and
     * BROADCAST's parent, each in the fixed part, ahead of the body and tail. */
    {
        ocw_send_reply in = {0}; in.channel_id = 7; memcpy(in.idem, idem, OCW_IDEM_SIZE);
        in.parent_id = 500; in.also_channel = 1; in.body = ocw_slice_str("both places");
        in.n_attach = 1; in.attach_ids[0] = 9;
        ROUNDTRIP(ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEND_REPLY, h, p);
        ocw_send_reply out = {0};
        CHECK(ocw_decode_send_reply(&p, &out) == OCW_OK);
        CHECK(out.also_channel == 1 && out.parent_id == 500 && slice_eq_str(out.body, "both places"));
        CHECK(out.n_attach == 1 && out.attach_ids[0] == 9);
    }
    {
        ocw_thread_reply in = { .message_id = 1003, .channel_id = 7, .parent_id = 500,
                               .author_id = 42, .server_time = 1, .reply_count = 4, .participant = 0,
                               .body = ocw_slice_str("both places"), .also_channel = 1 };
        ROUNDTRIP(ocw_encode_thread_reply(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_REPLY, h, p);
        ocw_thread_reply out = {0};
        CHECK(ocw_decode_thread_reply(&p, &out) == OCW_OK);
        CHECK(out.also_channel == 1 && out.parent_id == 500 && out.reply_count == 4);
    }
    {
        ocw_broadcast in;
        memset(&in, 0, sizeof in);
        in.message_id = 1003; in.channel_id = 7; in.author_id = 42; in.server_time = 1;
        in.body = ocw_slice_str("both places"); in.parent_id = 500;
        in.author_name = ocw_slice_str("Bot");
        ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK);
        CHECK(out.parent_id == 500 && slice_eq_str(out.body, "both places") && slice_eq_str(out.author_name, "Bot"));
    }
    /* A flag byte that is not a flag is malformed: SEND_REPLY's sits after
     * the channel, the idempotency token and the parent. */
    {
        ocw_send_reply in = {0}; in.channel_id = 7; memcpy(in.idem, idem, OCW_IDEM_SIZE);
        in.parent_id = 5; in.also_channel = 1; in.body = ocw_slice_str("x");
        uint8_t fr[256];
        ocw_wbuf w; ocw_wbuf_init(&w, fr, sizeof fr);
        CHECK(ocw_encode_send_reply(&w, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
        size_t at = OCW_HEADER_SIZE + 8 + OCW_IDEM_SIZE + 8;
        CHECK(fr[at] == 1);
        fr[at] = 2;
        ocw_header h; ocw_rbuf p; ocw_send_reply out = {0};
        CHECK(ocw_parse_frame(fr, w.len, &h, &p) == OCW_OK);
        CHECK(ocw_decode_send_reply(&p, &out) == OCW_E_MALFORMED);
    }
    /* THREAD_REPLY, participant set, WITH the optional attachment tail behind
     * it. `participant` is a fixed field sitting in front of that tail, so both
     * orders have to decode — the tail is exactly what a misplaced fixed field
     * runs into. */
    {
        ocw_thread_reply in = { .message_id = 1002, .channel_id = 7, .parent_id = 500,
                               .author_id = 42, .server_time = 1751200500000ull,
                               .reply_count = 3, .participant = 1,
                               .body = ocw_slice_str("a reply") };
        in.n_attach = 1; in.attach[0].id = 321; in.attach[0].filename = ocw_slice_str("t.pdf");
        in.attach[0].mime = ocw_slice_str("application/pdf"); in.attach[0].size = 88;
        ROUNDTRIP(ocw_encode_thread_reply(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_REPLY, h, p);
        ocw_thread_reply out = {0};
        CHECK(ocw_decode_thread_reply(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1002 && out.channel_id == 7 && out.parent_id == 500);
        CHECK(out.author_id == 42 && out.server_time == 1751200500000ull && out.reply_count == 3);
        CHECK(out.participant == 1);
        CHECK(slice_eq_str(out.body, "a reply"));
        CHECK(out.n_attach == 1 && out.attach[0].id == 321 && out.attach[0].size == 88);
        CHECK(slice_eq_str(out.attach[0].filename, "t.pdf"));
    }
    /* The same frame with participant clear and NO tail — the common case, and
     * the one where a stray byte would be read as the start of an attachment
     * count rather than simply shifting a field. */
    {
        ocw_thread_reply in = { .message_id = 1003, .channel_id = 7, .parent_id = 500,
                               .author_id = 42, .server_time = 1751200500001ull,
                               .reply_count = 4, .participant = 0,
                               .body = ocw_slice_str("not yours") };
        ROUNDTRIP(ocw_encode_thread_reply(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_REPLY, h, p);
        ocw_thread_reply out = {0};
        CHECK(ocw_decode_thread_reply(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1003 && out.reply_count == 4);
        CHECK(out.participant == 0);
        CHECK(slice_eq_str(out.body, "not yours"));
        CHECK(out.n_attach == 0);
    }
    /* Participant set, no tail: the byte must not be mistaken for one. */
    {
        ocw_thread_reply in = { .message_id = 1004, .channel_id = 7, .parent_id = 500,
                               .author_id = 42, .server_time = 1751200500002ull,
                               .reply_count = 5, .participant = 1,
                               .body = ocw_slice_str("") };
        ROUNDTRIP(ocw_encode_thread_reply(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_REPLY, h, p);
        ocw_thread_reply out = {0};
        CHECK(ocw_decode_thread_reply(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1004 && out.participant == 1 && out.n_attach == 0);
        CHECK(out.body.len == 0);
    }
    {
        ocw_list_thread in = { 7, 500 };
        ROUNDTRIP(ocw_encode_list_thread(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_THREAD, h, p);
        ocw_list_thread out;
        CHECK(ocw_decode_list_thread(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.parent_id == 500);
    }
    {
        ocw_thread in = { 500, 3, 1 };
        ROUNDTRIP(ocw_encode_thread(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD, h, p);
        ocw_thread out;
        CHECK(ocw_decode_thread(&p, &out) == OCW_OK);
        CHECK(out.truncated == 1);
        CHECK(out.parent_id == 500 && out.count == 3);
    }
    {
        ocw_thread_meta in = { .message_id = 500, .reply_count = 3, .last_reply_at = 1751200500000ull };
        ROUNDTRIP(ocw_encode_thread_meta(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_META, h, p);
        ocw_thread_meta out;
        CHECK(ocw_decode_thread_meta(&p, &out) == OCW_OK);
        CHECK(out.message_id == 500 && out.reply_count == 3 && out.last_reply_at == 1751200500000ull);
        CHECK(out.n_repliers == 0);
    }
    {   /* The repliers, newest first (REQ-060): as many as there are, up to three. */
        ocw_thread_meta in = { 501, 7, 1751200600000ull, 3, { 42, 7, 9001 } };
        ROUNDTRIP(ocw_encode_thread_meta(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_META, h, p);
        ocw_thread_meta out;
        memset(&out, 0, sizeof out);
        CHECK(ocw_decode_thread_meta(&p, &out) == OCW_OK);
        CHECK(out.message_id == 501 && out.reply_count == 7 && out.n_repliers == 3);
        CHECK(out.repliers[0] == 42 && out.repliers[1] == 7 && out.repliers[2] == 9001);
    }
    {   /* More than three are never sent, and a frame claiming more is refused. */
        ocw_thread_meta in = { 502, 9, 1, 5, { 1, 2, 3 } };
        ROUNDTRIP(ocw_encode_thread_meta(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_META, h, p);
        ocw_thread_meta out;
        CHECK(ocw_decode_thread_meta(&p, &out) == OCW_OK && out.n_repliers == 3);
        uint8_t bad[8 + 4 + 8 + 1 + 8 * 4];
        memset(bad, 0, sizeof bad);
        bad[20] = 4;
        ocw_rbuf br; ocw_rbuf_init(&br, bad, sizeof bad);
        CHECK(ocw_decode_thread_meta(&br, &out) == OCW_E_MALFORMED);
    }
}

/* The CROSS-CHANNEL thread view's frames (REQ-062, ARCH-104) — a different set
 * from the ones above, which open one thread in one channel.
 *
 * THREAD_SUMMARY is the one that earns the care: it is a repeated list, streamed
 * one frame per thread, and a repeated list is the shape where an added or
 * misplaced field shifts every entry after the first rather than corrupting the
 * one it is in. That is the failure the protocol version exists to make loud,
 * and it has moved for exactly this reason before (USER_LIST, twice). */
/* A frame that fails to encode is taken back OUT of the buffer (oc_frame_end),
 * so `w.len` only ever ends on a whole frame. Pinned from all three sides,
 * because the callers that never check the result -- most of them -- are exactly
 * the ones this protects: they send `w.len`, and it must not include half a frame
 * with an unwritten length. */
static void test_failed_frame_rolls_back(void) {
    static uint8_t big[2 * OCW_MAX_FRAME_SIZE];
    static ocw_channel_list_entry ents[300];
    static char topic[OCW_MAX_TOPIC + 1];
    memset(topic, 'T', OCW_MAX_TOPIC); topic[OCW_MAX_TOPIC] = '\0';
    for (int i = 0; i < 300; i++) {
        memset(&ents[i], 0, sizeof ents[i]);
        ents[i].channel_id = (uint64_t)(i + 1);
        ents[i].name = ocw_slice_str("a-channel");
        ents[i].topic = ocw_slice_str(topic);
        ents[i].kind = OCW_CHANNEL_KIND;
    }
    ocw_channel_list huge = { 300, ents };   /* ~110 KB: past the frame limit */

    /* 1. It does not fit the BUFFER: overflow, and nothing is left behind. */
    {
        uint8_t small[512]; ocw_wbuf w; ocw_wbuf_init(&w, small, sizeof small);
        CHECK(ocw_encode_channel_list(&w, OCW_PROTOCOL_VERSION, &huge) == OCW_E_OVERFLOW);
        CHECK(w.len == 0);
    }
    /* 2. It fits the buffer but not the WIRE: too large, and nothing left behind. */
    {
        ocw_wbuf w; ocw_wbuf_init(&w, big, sizeof big);
        CHECK(ocw_encode_channel_list(&w, OCW_PROTOCOL_VERSION, &huge) == OCW_E_TOO_LARGE);
        CHECK(w.len == 0);
    }
    /* 3. After a good frame: the good one survives whole, the bad one is gone,
     *    and what is in the buffer still parses as exactly that good frame. */
    {
        uint8_t buf[256]; ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
        CHECK(ocw_encode_mark_all_read(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
        size_t good = w.len;
        CHECK(ocw_encode_channel_list(&w, OCW_PROTOCOL_VERSION, &huge) == OCW_E_OVERFLOW);
        CHECK(w.len == good);
        ocw_header h; ocw_rbuf pl;
        CHECK(ocw_parse_frame(buf, w.len, &h, &pl) == OCW_OK);
        CHECK(h.msg_type == OCW_MSG_MARK_ALL_READ && (size_t)h.length + 4u == good);
    }
}

/* MARK_ALL_READ has no body: the frame's presence is the whole message. Pinned,
 * because "no body" is a layout -- a field added later is a version bump, and a
 * payload that grew without one is what this catches. */
/* The two description frames (REQ-034), including an empty description -- the
 * daemon's answer when none is set, which must round-trip as empty and not as
 * a decode error. */
static void test_channel_description_frames(void) {
    {
        ocw_get_channel_info gi = { 4343 }, go = { 0 };
        ROUNDTRIP(ocw_encode_get_channel_info(&w, OCW_PROTOCOL_VERSION, &gi), OCW_MSG_GET_CHANNEL_INFO, h, p);
        CHECK(ocw_decode_get_channel_info(&p, &go) == OCW_OK && go.channel_id == 4343);
    }
    {
        ocw_get_channel_description in = { 4242 };
        ROUNDTRIP(ocw_encode_get_channel_description(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_GET_CHANNEL_DESCRIPTION, h, p);
        ocw_get_channel_description out;
        CHECK(ocw_decode_get_channel_description(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 4242);
    }
    {
        ocw_channel_description in = { 4242, ocw_slice_str("Purpose, norms, links.") };
        ROUNDTRIP(ocw_encode_channel_description(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_CHANNEL_DESCRIPTION, h, p);
        ocw_channel_description out;
        CHECK(ocw_decode_channel_description(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 4242);
        CHECK(out.description.len == strlen("Purpose, norms, links.") &&
              memcmp(out.description.ptr, "Purpose, norms, links.", out.description.len) == 0);
    }
    {
        ocw_channel_description in = { 7, ocw_slice_str("") };
        ROUNDTRIP(ocw_encode_channel_description(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_CHANNEL_DESCRIPTION, h, p);
        ocw_channel_description out;
        CHECK(ocw_decode_channel_description(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.description.len == 0);
    }
}

static void test_mark_all_read_frame(void) {
    ROUNDTRIP(ocw_encode_mark_all_read(&w, OCW_PROTOCOL_VERSION), OCW_MSG_MARK_ALL_READ, h, p);
    CHECK(h.version == OCW_PROTOCOL_VERSION);
    CHECK(p.len == 0);
}

static void test_thread_list_frames(void) {
    {
        ocw_list_threads in = { OCW_THREADF_UNREAD };
        ROUNDTRIP(ocw_encode_list_threads(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_THREADS, h, p);
        ocw_list_threads out;
        CHECK(ocw_decode_list_threads(&p, &out) == OCW_OK);
        CHECK(out.filter == OCW_THREADF_UNREAD);
    }
    {
        ocw_list_threads in = { OCW_THREADF_ALL };
        ROUNDTRIP(ocw_encode_list_threads(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_THREADS, h, p);
        ocw_list_threads out;
        CHECK(ocw_decode_list_threads(&p, &out) == OCW_OK);
        CHECK(out.filter == OCW_THREADF_ALL);
    }
    /* Every field distinct, and none of them a value another field could hold —
     * a round-trip whose fields all read 0 or 1 passes just as happily when two
     * of them are swapped. */
    {
        ocw_thread_summary in = { 0 };
        in.root_id = 0x1122334455667788ull;
        in.channel_id = 77;
        in.root_author = 4242;
        in.root_at = 1751200500000ull;
        in.last_reply_at = 1751200999000ull;
        in.reply_count = 17;
        in.unread = 5;
        in.following = 1;
        in.preview = ocw_slice_str("the root's first line");
        ROUNDTRIP(ocw_encode_thread_summary(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_SUMMARY, h, p);
        ocw_thread_summary out = { 0 };
        CHECK(ocw_decode_thread_summary(&p, &out) == OCW_OK);
        CHECK(out.root_id == 0x1122334455667788ull);
        CHECK(out.channel_id == 77 && out.root_author == 4242);
        CHECK(out.root_at == 1751200500000ull && out.last_reply_at == 1751200999000ull);
        /* reply_count and unread are adjacent u32s of the same width: the one
         * pair a shifted field would swap without any decode error at all. */
        CHECK(out.reply_count == 17 && out.unread == 5);
        CHECK(out.following == 1);
        CHECK(slice_eq_str(out.preview, "the root's first line"));
    }
    /* An unfollowed thread with nothing unread and no preview. `following` is
     * the flag the client drops a row on, so the false case has to decode as
     * false rather than as whatever the last frame left behind. */
    {
        ocw_thread_summary in = { 0 };
        in.root_id = 900; in.channel_id = 1; in.root_author = 2;
        in.reply_count = 0; in.unread = 0; in.following = 0;
        in.preview = ocw_slice_str("");
        ROUNDTRIP(ocw_encode_thread_summary(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_SUMMARY, h, p);
        ocw_thread_summary out = { 0 };
        out.following = 1;                       /* poison: must be overwritten */
        CHECK(ocw_decode_thread_summary(&p, &out) == OCW_OK);
        CHECK(out.root_id == 900 && out.following == 0);
        CHECK(out.reply_count == 0 && out.unread == 0 && out.preview.len == 0);
    }
    /* Two summaries back to back in ONE buffer, decoded in sequence. This is how
     * they actually arrive, and it is the only arrangement that catches an
     * encoder writing a field the decoder does not read: a single frame is
     * bounded by its own length and hides the drift. */
    {
        ocw_thread_summary a = { 0 }, b = { 0 };
        a.root_id = 11; a.channel_id = 1; a.root_author = 2; a.root_at = 100;
        a.last_reply_at = 200; a.reply_count = 3; a.unread = 1; a.following = 1;
        a.preview = ocw_slice_str("first");
        b.root_id = 22; b.channel_id = 2; b.root_author = 3; b.root_at = 300;
        b.last_reply_at = 400; b.reply_count = 9; b.unread = 4; b.following = 0;
        b.preview = ocw_slice_str("second");
        ocw_wbuf w2; ocw_wbuf_init(&w2, frame, sizeof frame);
        CHECK(ocw_encode_thread_summary(&w2, OCW_PROTOCOL_VERSION, &a) == OCW_OK);
        CHECK(ocw_encode_thread_summary(&w2, OCW_PROTOCOL_VERSION, &b) == OCW_OK);
        size_t pos = 0;
        ocw_thread_summary got[2] = {{0}};
        for (int i = 0; i < 2; i++) {
            ocw_header hh; ocw_rbuf pp;
            CHECK(ocw_parse_frame(frame + pos, w2.len - pos, &hh, &pp) == OCW_OK);
            CHECK(hh.msg_type == OCW_MSG_THREAD_SUMMARY);
            CHECK(ocw_decode_thread_summary(&pp, &got[i]) == OCW_OK);
            pos += (size_t)hh.length + 4u;
        }
        CHECK(pos == w2.len);                    /* nothing left over, nothing short */
        CHECK(got[0].root_id == 11 && got[0].unread == 1 && got[0].following == 1);
        CHECK(slice_eq_str(got[0].preview, "first"));
        CHECK(got[1].root_id == 22 && got[1].unread == 4 && got[1].following == 0);
        CHECK(slice_eq_str(got[1].preview, "second"));
    }
    {
        ocw_threads in = { 42 };
        ROUNDTRIP(ocw_encode_threads(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREADS, h, p);
        ocw_threads out;
        CHECK(ocw_decode_threads(&p, &out) == OCW_OK);
        CHECK(out.count == 42);
    }
    {
        ocw_set_thread_follow in = { 500, 7, 1 };
        ROUNDTRIP(ocw_encode_set_thread_follow(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_THREAD_FOLLOW, h, p);
        ocw_set_thread_follow out = { 0, 0, 0 };
        CHECK(ocw_decode_set_thread_follow(&p, &out) == OCW_OK);
        CHECK(out.root_id == 500 && out.channel_id == 7 && out.on == 1);
    }
    {   /* The unfollow, which outranks having replied — so it must survive the
         * wire as 0 and not as "field absent". */
        ocw_set_thread_follow in = { 501, 8, 0 };
        ROUNDTRIP(ocw_encode_set_thread_follow(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_THREAD_FOLLOW, h, p);
        ocw_set_thread_follow out = { 0, 0, 1 };  /* poison */
        CHECK(ocw_decode_set_thread_follow(&p, &out) == OCW_OK);
        CHECK(out.root_id == 501 && out.channel_id == 8 && out.on == 0);
    }
    {
        ocw_mark_thread_read in = { 500, 1234 };
        ROUNDTRIP(ocw_encode_mark_thread_read(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MARK_THREAD_READ, h, p);
        ocw_mark_thread_read out;
        CHECK(ocw_decode_mark_thread_read(&p, &out) == OCW_OK);
        CHECK(out.root_id == 500 && out.up_to == 1234);
    }
    {   /* up_to 0 means "everything in it", which is what opening a thread
         * means — a documented value, not an unset field. */
        ocw_mark_thread_read in = { 500, 0 };
        ROUNDTRIP(ocw_encode_mark_thread_read(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MARK_THREAD_READ, h, p);
        ocw_mark_thread_read out = { 0, 999 };    /* poison */
        CHECK(ocw_decode_mark_thread_read(&p, &out) == OCW_OK);
        CHECK(out.root_id == 500 && out.up_to == 0);
    }
}

static void test_unfurl_frame(void) {
    /* UNFURL (REQ-222, ARCH-105): the async preview fan-out + backfill replay. */
    ocw_unfurl in = { 1001, 7, ocw_slice_str("https://example.com/a"),
                     ocw_slice_str("Example Title"), ocw_slice_str("A description.") };
    ROUNDTRIP(ocw_encode_unfurl(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_UNFURL, h, p);
    ocw_unfurl out;
    CHECK(ocw_decode_unfurl(&p, &out) == OCW_OK);
    CHECK(out.message_id == 1001 && out.channel_id == 7);
    CHECK(slice_eq_str(out.url, "https://example.com/a"));
    CHECK(slice_eq_str(out.title, "Example Title"));
    CHECK(slice_eq_str(out.descr, "A description."));
}

static void test_forward_frame(void) {
    /* FORWARD (REQ-057): the resolved reference, fanned after the BROADCAST and
     * replayed on backfill. Populated and empty, per TESTING.md 2.2. */
    {
        ocw_forward in = { 1001, 7, 3, 909, 42, ocw_slice_str("the original text"), 2,
                          ocw_slice_str("report.txt"), 0 };
        ROUNDTRIP(ocw_encode_forward(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FORWARD, h, p);
        ocw_forward out;
        CHECK(ocw_decode_forward(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1001 && out.channel_id == 7);
        CHECK(out.src_channel == 3 && out.src_message == 909 && out.src_author == 42);
        CHECK(slice_eq_str(out.src_excerpt, "the original text"));
        CHECK(out.n_attach == 2);
        CHECK(slice_eq_str(out.src_attach_name, "report.txt"));
        CHECK(out.src_action == 0);
    }
    {
        /* An empty excerpt is ordinary: a message can be nothing but a file. */
        ocw_forward in = { 1002, 7, 3, 910, 42, ocw_slice_str(""), 0, ocw_slice_str(""), 0 };
        ROUNDTRIP(ocw_encode_forward(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FORWARD, h, p);
        ocw_forward out;
        CHECK(ocw_decode_forward(&p, &out) == OCW_OK);
        CHECK(out.src_excerpt.len == 0 && out.n_attach == 0);
        CHECK(out.src_attach_name.len == 0);
        CHECK(out.src_message == 910);
    }
    {
        /* A forward of an action (REQ-058): the excerpt is its text, and the
         * flag is the last byte, so a dropped one fails the decode. */
        ocw_forward in = { 1003, 7, 3, 911, 42, ocw_slice_str("is away"), 0, ocw_slice_str(""), 1 };
        ROUNDTRIP(ocw_encode_forward(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FORWARD, h, p);
        ocw_forward out;
        CHECK(ocw_decode_forward(&p, &out) == OCW_OK);
        CHECK(out.src_action == 1 && slice_eq_str(out.src_excerpt, "is away"));
    }
}

/* Polls (REQ-225): each frame both ways, and an option count past the cap
 * refused rather than read into a fixed array. */
static void test_poll_frames(void) {
    {
        ocw_post_poll in;
        memset(&in, 0, sizeof in);
        in.channel_id = 7; in.parent_id = 900; memset(in.idem, 0xAB, OCW_IDEM_SIZE);
        in.question = ocw_slice_str("Lunch?"); in.flags = OCW_POLL_MULTI | OCW_POLL_ANONYMOUS;
        in.close_at_ms = 1700000000000ull; in.n_options = 3;
        in.options[0] = ocw_slice_str("Tacos"); in.options[1] = ocw_slice_str("Soup");
        in.options[2] = ocw_slice_str("");
        ROUNDTRIP(ocw_encode_post_poll(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_POST_POLL, h, p);
        ocw_post_poll out;
        CHECK(ocw_decode_post_poll(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.parent_id == 900 && out.idem[0] == 0xAB && out.idem[OCW_IDEM_SIZE - 1] == 0xAB);
        CHECK(slice_eq_str(out.question, "Lunch?"));
        CHECK(out.flags == (OCW_POLL_MULTI | OCW_POLL_ANONYMOUS) && out.close_at_ms == 1700000000000ull);
        CHECK(out.n_options == 3 && slice_eq_str(out.options[1], "Soup") && out.options[2].len == 0);
    }
    {
        ocw_vote in = { 7, 1001, 2, { 0, 2 } };
        ROUNDTRIP(ocw_encode_vote(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_VOTE, h, p);
        ocw_vote out;
        CHECK(ocw_decode_vote(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.message_id == 1001 && out.count == 2);
        CHECK(out.picks[0] == 0 && out.picks[1] == 2);
    }
    {
        /* No picks: the vote withdrawn. */
        ocw_vote in = { 7, 1001, 0, { 0 } };
        ROUNDTRIP(ocw_encode_vote(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_VOTE, h, p);
        ocw_vote out;
        CHECK(ocw_decode_vote(&p, &out) == OCW_OK);
        CHECK(out.count == 0);
    }
    {
        ocw_poll_msg in;
        memset(&in, 0, sizeof in);
        in.message_id = 1001; in.channel_id = 7; in.flags = OCW_POLL_MULTI | OCW_POLL_HAS_MINE;
        in.close_at_ms = 5; in.voters = 4; in.mine = 0x5; in.n_options = 3;
        in.options[0] = (ocw_poll_option){ ocw_slice_str("Tacos"), 3 };
        in.options[1] = (ocw_poll_option){ ocw_slice_str("Soup"), 0 };
        in.options[2] = (ocw_poll_option){ ocw_slice_str("Salad"), 2 };
        ROUNDTRIP(ocw_encode_poll(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_POLL, h, p);
        ocw_poll_msg out;
        CHECK(ocw_decode_poll(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1001 && out.channel_id == 7 && out.close_at_ms == 5);
        CHECK(out.flags == (OCW_POLL_MULTI | OCW_POLL_HAS_MINE) && out.voters == 4 && out.mine == 0x5);
        CHECK(out.n_options == 3 && slice_eq_str(out.options[2].label, "Salad") && out.options[2].count == 2);
        CHECK(out.options[1].count == 0);
    }
    {
        ocw_list_poll_voters in = { 7, 1001 };
        ROUNDTRIP(ocw_encode_list_poll_voters(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_POLL_VOTERS, h, p);
        ocw_list_poll_voters out;
        CHECK(ocw_decode_list_poll_voters(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.message_id == 1001);
    }
    {
        ocw_poll_voter in[3] = { { 0, 42 }, { 2, 42 }, { 1, 43 } };
        ROUNDTRIP(ocw_encode_poll_voters(&w, OCW_PROTOCOL_VERSION, 1001, in, 3), OCW_MSG_POLL_VOTERS, h, p);
        ocw_poll_voter out[2]; uint16_t n = 0; uint64_t mid = 0;
        CHECK(ocw_decode_poll_voters(&p, out, 2, &n, &mid) == OCW_OK);
        CHECK(mid == 1001 && n == 3);
        CHECK(out[0].option == 0 && out[0].user_id == 42 && out[1].option == 2);
    }
    {
        ocw_edit_poll in;
        memset(&in, 0, sizeof in);
        in.channel_id = 7; in.message_id = 1001; in.flags = OCW_POLL_MULTI; in.close_at_ms = 99;
        in.n_options = 2; in.options[0] = ocw_slice_str("Yes"); in.options[1] = ocw_slice_str("No");
        ROUNDTRIP(ocw_encode_edit_poll(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EDIT_POLL, h, p);
        ocw_edit_poll out;
        CHECK(ocw_decode_edit_poll(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.message_id == 1001 && out.flags == OCW_POLL_MULTI && out.close_at_ms == 99);
        CHECK(out.n_options == 2 && slice_eq_str(out.options[1], "No"));
    }
    {
        /* Eleven options: the encoder clamps to the cap... */
        ocw_post_poll in;
        memset(&in, 0, sizeof in);
        in.question = ocw_slice_str("q"); in.n_options = OCW_POLL_MAX_OPTIONS + 1;
        for (int i = 0; i < OCW_POLL_MAX_OPTIONS; i++) in.options[i] = ocw_slice_str("x");
        ROUNDTRIP(ocw_encode_post_poll(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_POST_POLL, h, p);
        ocw_post_poll out;
        CHECK(ocw_decode_post_poll(&p, &out) == OCW_OK);
        CHECK(out.n_options == OCW_POLL_MAX_OPTIONS);
    }
    {
        /* ...and a frame that claims more is refused. */
        uint8_t raw[64]; ocw_wbuf w; ocw_wbuf_init(&w, raw, sizeof raw);
        ocw_w_u64(&w, 7); ocw_w_u64(&w, 1001); ocw_w_u8(&w, OCW_POLL_MAX_OPTIONS + 1);
        for (int i = 0; i <= OCW_POLL_MAX_OPTIONS; i++) ocw_w_u8(&w, 0);
        ocw_rbuf p; ocw_rbuf_init(&p, raw, w.len);
        ocw_vote out;
        CHECK(ocw_decode_vote(&p, &out) == OCW_E_MALFORMED);
    }
}

/* To-do lists: the three requests, and TODO, a range of a list's tasks a
 * frame -- a full range of the longest tasks within a frame -- with the
 * bounds a decoder holds to. */
static void test_todo_frames(void) {
    {
        ocw_todo_add in = { 7, 1001, ocw_slice_str("Book the room"), ocw_slice_str("the big one") };
        ROUNDTRIP(ocw_encode_todo_add(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_TODO_ADD, h, p);
        ocw_todo_add out;
        CHECK(ocw_decode_todo_add(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.message_id == 1001);
        CHECK(slice_eq_str(out.name, "Book the room") && slice_eq_str(out.description, "the big one"));
    }
    {
        ocw_todo_mark in = { 7, 1001, 199, 1 };
        ROUNDTRIP(ocw_encode_todo_mark(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_TODO_MARK, h, p);
        ocw_todo_mark out;
        CHECK(ocw_decode_todo_mark(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.message_id == 1001 && out.task == 199 && out.done == 1);
    }
    {
        ocw_todo_rename in = { 7, 1001, ocw_slice_str("Launch day") };
        ROUNDTRIP(ocw_encode_todo_rename(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_TODO_RENAME, h, p);
        ocw_todo_rename out;
        CHECK(ocw_decode_todo_rename(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.message_id == 1001 && slice_eq_str(out.title, "Launch day"));
    }
    {
        static ocw_todo_msg in, out;
        memset(&in, 0, sizeof in);
        in.message_id = 1001; in.channel_id = 7; in.author_id = 42; in.title = ocw_slice_str("Launch day");
        in.total = 45; in.first = 40; in.n = 2;
        in.tasks[0] = (ocw_todo_task){ ocw_slice_str("Tag it"), ocw_slice_str(""), 1, 43, 1700000000000ull };
        in.tasks[1] = (ocw_todo_task){ ocw_slice_str("Tell people"), ocw_slice_str("everyone"), 0, 0, 0 };
        ROUNDTRIP(ocw_encode_todo(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_TODO, h, p);
        CHECK(ocw_decode_todo(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1001 && out.channel_id == 7 && out.author_id == 42 && slice_eq_str(out.title, "Launch day"));
        CHECK(out.total == 45 && out.first == 40 && out.n == 2);
        CHECK(slice_eq_str(out.tasks[0].name, "Tag it") && out.tasks[0].description.len == 0);
        CHECK(out.tasks[0].done == 1 && out.tasks[0].done_by == 43 && out.tasks[0].done_at_ms == 1700000000000ull);
        CHECK(slice_eq_str(out.tasks[1].description, "everyone") && out.tasks[1].done == 0 && out.tasks[1].done_by == 0);
    }
    {
        /* The largest frame there is: a full range, every name and description
         * at its limit, inside OCW_MAX_FRAME_SIZE. */
        static char nm[OCW_TODO_NAME_MAX], ds[OCW_TODO_DESC_MAX], tt[OCW_TODO_TITLE_MAX];
        memset(nm, 'n', sizeof nm); memset(ds, 'd', sizeof ds); memset(tt, 't', sizeof tt);
        static ocw_todo_msg in, out;
        memset(&in, 0, sizeof in);
        in.message_id = 1; in.channel_id = 2; in.author_id = 3;
        in.title = (ocw_slice){ (const uint8_t *)tt, sizeof tt };
        in.total = OCW_TODO_MAX_TASKS; in.first = OCW_TODO_MAX_TASKS - OCW_TODO_CHUNK; in.n = OCW_TODO_CHUNK;
        for (unsigned i = 0; i < OCW_TODO_CHUNK; i++)
            in.tasks[i] = (ocw_todo_task){ { (const uint8_t *)nm, sizeof nm }, { (const uint8_t *)ds, sizeof ds }, 1, 9, 9 };
        ROUNDTRIP(ocw_encode_todo(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_TODO, h, p);
        CHECK(w.len <= OCW_MAX_FRAME_SIZE);
        CHECK(ocw_decode_todo(&p, &out) == OCW_OK);
        CHECK(out.n == OCW_TODO_CHUNK && out.tasks[OCW_TODO_CHUNK - 1].description.len == OCW_TODO_DESC_MAX);
    }
    {
        /* A range past the list, more than a frame's worth, or a list past the
         * cap: the encoder refuses to write one. */
        static ocw_todo_msg in;
        memset(&in, 0, sizeof in);
        uint8_t raw[256]; ocw_wbuf w2;
        in.total = 3; in.first = 2; in.n = 2;
        ocw_wbuf_init(&w2, raw, sizeof raw);
        CHECK(ocw_encode_todo(&w2, OCW_PROTOCOL_VERSION, &in) == OCW_E_MALFORMED);
        in.total = OCW_TODO_MAX_TASKS + 1; in.first = 0; in.n = 0;
        ocw_wbuf_init(&w2, raw, sizeof raw);
        CHECK(ocw_encode_todo(&w2, OCW_PROTOCOL_VERSION, &in) == OCW_E_MALFORMED);
        in.total = OCW_TODO_MAX_TASKS; in.n = OCW_TODO_CHUNK + 1;
        ocw_wbuf_init(&w2, raw, sizeof raw);
        CHECK(ocw_encode_todo(&w2, OCW_PROTOCOL_VERSION, &in) == OCW_E_MALFORMED);
    }
    {
        /* ...and a frame that claims one is refused by the decoder. */
        uint8_t raw[128]; ocw_wbuf w2; ocw_wbuf_init(&w2, raw, sizeof raw);
        ocw_w_u64(&w2, 1); ocw_w_u64(&w2, 2); ocw_w_u64(&w2, 3); ocw_w_str(&w2, ocw_slice_str("t"));
        ocw_w_u16(&w2, 1); ocw_w_u16(&w2, 1); ocw_w_u8(&w2, 1);
        ocw_rbuf p2; ocw_rbuf_init(&p2, raw, w2.len);
        static ocw_todo_msg out;
        CHECK(ocw_decode_todo(&p2, &out) == OCW_E_MALFORMED);
    }
    {
        /* A mark's state is 0 or 1: anything else is malformed. */
        uint8_t raw[32]; ocw_wbuf w2; ocw_wbuf_init(&w2, raw, sizeof raw);
        ocw_w_u64(&w2, 7); ocw_w_u64(&w2, 1001); ocw_w_u16(&w2, 0); ocw_w_u8(&w2, 2);
        ocw_rbuf p2; ocw_rbuf_init(&p2, raw, w2.len);
        ocw_todo_mark out;
        CHECK(ocw_decode_todo_mark(&p2, &out) == OCW_E_MALFORMED);
    }
}

/* ACTION (REQ-058, ARCH-115), and the action byte every excerpt frame carries.
 * Each excerpt's flag is the LAST field it writes, so the cases set it to 1:
 * a decoder that forgot it would read short and fail rather than pass on a 0
 * it never read. */
static void test_action_frames(void) {
    {
        ocw_action in = { 1001, 7, 42, ocw_slice_str("GitHub CI"), 4, 7 };
        ROUNDTRIP(ocw_encode_action(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_ACTION, h, p);
        ocw_action out;
        CHECK(ocw_decode_action(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1001 && out.channel_id == 7 && out.actor_id == 42);
        CHECK(slice_eq_str(out.actor_name, "GitHub CI"));
        CHECK(out.text_start == 4 && out.text_len == 7);
    }
    {
        /* Not (or no longer) an action: text_len 0, and no name. */
        ocw_action in = { 1002, 7, 0, ocw_slice_str(""), 0, 0 };
        ROUNDTRIP(ocw_encode_action(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_ACTION, h, p);
        ocw_action out;
        CHECK(ocw_decode_action(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1002 && out.text_len == 0 && out.actor_name.len == 0);
    }
    {
        ocw_pinned_msg in = { 1001, 7, 42, 5, 43, 6, ocw_slice_str("is away"), ocw_slice_str(""), 1 };
        ROUNDTRIP(ocw_encode_pinned_msg(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PINNED_MSG, h, p);
        ocw_pinned_msg out;
        CHECK(ocw_decode_pinned_msg(&p, &out) == OCW_OK);
        CHECK(out.action == 1 && slice_eq_str(out.body, "is away") && out.pinned_by == 43);
    }
    {
        ocw_saved_msg in = { 1001, 7, 42, 5, 6, ocw_slice_str("is away"), ocw_slice_str("a.txt"), 1,
                            1746230400000ull, 1746240000000ull };
        ROUNDTRIP(ocw_encode_saved_msg(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SAVED_MSG, h, p);
        ocw_saved_msg out;
        CHECK(ocw_decode_saved_msg(&p, &out) == OCW_OK);
        CHECK(out.action == 1 && slice_eq_str(out.body, "is away") && slice_eq_str(out.attach_name, "a.txt"));
        CHECK(out.remind_at_ms == 1746230400000ull);   /* its reminder (REQ-283) */
        CHECK(out.done_at_ms == 1746240000000ull);     /* checked off (REQ-231) */
    }
    {   /* A reminder asked for, and told to every device (REQ-283). */
        ocw_save_item in = { 1001, OCW_SAVE_ADD, 1746230400000ull };
        ROUNDTRIP(ocw_encode_save_item(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SAVE_ITEM, h, p);
        ocw_save_item out;
        CHECK(ocw_decode_save_item(&p, &out) == OCW_OK && out.message_id == 1001 &&
              out.op == OCW_SAVE_ADD && out.remind_at_ms == 1746230400000ull);
    }
    {
        ocw_saved_updated in = { 1001, OCW_SAVE_DONE, 6, 1746230400000ull, 1746240000000ull };
        ROUNDTRIP(ocw_encode_saved_updated(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SAVED_UPDATED, h, p);
        ocw_saved_updated out;
        CHECK(ocw_decode_saved_updated(&p, &out) == OCW_OK && out.message_id == 1001 && out.op == OCW_SAVE_DONE &&
              out.saved_at == 6 && out.remind_at_ms == 1746230400000ull && out.done_at_ms == 1746240000000ull);
    }
    {   /* To-do items (REQ-231): SET_TODO, TODO_ITEM, TODOS; text past its cap refused. */
        ocw_set_todo in = { OCW_TODO_ADD, 0, ocw_slice_str("Send the report"), 1746300000000ull, 1746290000000ull };
        ROUNDTRIP(ocw_encode_set_todo(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_TODO, h, p);
        ocw_set_todo out;
        CHECK(ocw_decode_set_todo(&p, &out) == OCW_OK && out.op == OCW_TODO_ADD && out.id == 0 &&
              slice_eq_str(out.text, "Send the report") && out.due_ms == 1746300000000ull && out.remind_at_ms == 1746290000000ull);
    }
    {
        ocw_todo_item ti = { 77, ocw_slice_str("Send the report"), 1746300000000ull, 0, 1746310000000ull, 5, 0 };
        ROUNDTRIP(ocw_encode_todo_item(&w, OCW_PROTOCOL_VERSION, &ti), OCW_MSG_TODO_ITEM, h, p);
        ocw_todo_item to;
        CHECK(ocw_decode_todo_item(&p, &to) == OCW_OK && to.id == 77 && slice_eq_str(to.text, "Send the report") &&
              to.due_ms == 1746300000000ull && to.done_at_ms == 1746310000000ull && to.created_at_ms == 5 && !to.deleted);
    }
    {
        ROUNDTRIP(ocw_encode_todos(&w, OCW_PROTOCOL_VERSION, 12), OCW_MSG_TODOS, h, p);
        uint32_t cnt = 0;
        CHECK(ocw_decode_todos(&p, &cnt) == OCW_OK && cnt == 12);
    }
    {
        static char longtext[OCW_TODO_TEXT_MAX + 2];
        memset(longtext, 'x', OCW_TODO_TEXT_MAX + 1); longtext[OCW_TODO_TEXT_MAX + 1] = 0;
        ocw_set_todo big = { OCW_TODO_ADD, 0, ocw_slice_str(longtext), 0, 0 };
        static uint8_t bb[1024]; ocw_wbuf bw; ocw_wbuf_init(&bw, bb, sizeof bb);
        CHECK(ocw_encode_set_todo(&bw, OCW_PROTOCOL_VERSION, &big) != OCW_OK);
    }
    {
        ocw_activity_entry in = { 1, 1001, 7, 42, 5, ocw_slice_str("waves at @dana"), 1 };
        ROUNDTRIP(ocw_encode_activity_entry(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_ACTIVITY_ENTRY, h, p);
        ocw_activity_entry out;
        CHECK(ocw_decode_activity_entry(&p, &out) == OCW_OK);
        CHECK(out.action == 1 && out.actor_id == 42 && slice_eq_str(out.text, "waves at @dana"));
    }
    {
        ocw_thread_summary in = { 0 };
        in.root_id = 900; in.channel_id = 1; in.root_author = 2;
        in.preview = ocw_slice_str("is away"); in.action = 1;
        ROUNDTRIP(ocw_encode_thread_summary(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_SUMMARY, h, p);
        ocw_thread_summary out = { 0 };
        CHECK(ocw_decode_thread_summary(&p, &out) == OCW_OK);
        CHECK(out.action == 1 && slice_eq_str(out.preview, "is away"));
    }
    {
        ocw_channel_list_entry ents[2] = {
            { .channel_id = 1, .name = ocw_slice_str("general"), .kind = OCW_CHANNEL_KIND,
              .preview = ocw_slice_str("is away"), .preview_author = 42, .preview_action = 1 },
            { .channel_id = 2, .name = ocw_slice_str("random"), .kind = OCW_CHANNEL_KIND,
              .preview = ocw_slice_str("/me"), .preview_author = 43, .preview_action = 0,
              .last_visit = 1767225600000ull, .may_leave = 1 },
        };
        ocw_channel_list in = { 2, ents };
        ROUNDTRIP(ocw_encode_channel_list(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CHANNEL_LIST, h, p);
        ocw_channel_list_entry out[2]; uint16_t n = 0;
        CHECK(ocw_decode_channel_list(&p, out, 2, &n) == OCW_OK);
        CHECK(n == 2 && out[0].preview_action == 1 && out[0].preview_author == 42);
        CHECK(out[1].preview_action == 0 && slice_eq_str(out[1].preview, "/me"));
        CHECK(out[1].last_visit == 1767225600000ull && out[1].may_leave == 1 && out[0].last_visit == 0 && out[0].may_leave == 0);
    }
    {   /* CHANNEL_VISITED: the channel, and nothing after it. */
        ocw_channel_ref vin = { 77 }, vout = { 0 };
        ROUNDTRIP(ocw_encode_channel_visited(&w, OCW_PROTOCOL_VERSION, &vin), OCW_MSG_CHANNEL_VISITED, h, p);
        CHECK(ocw_decode_channel_visited(&p, &vout) == OCW_OK && vout.channel_id == 77);
    }
    {
        ocw_search_result_entry ents[1] = { { 1001, 7, 42, 5, ocw_slice_str("is away"), 1, 0, 0, 0 } };
        ocw_search_results in = { 1, ents, 0 };
        ROUNDTRIP(ocw_encode_search_results(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEARCH_RESULTS, h, p);
        ocw_search_result_entry out[1]; uint16_t n = 0; uint8_t trunc = 9;
        CHECK(ocw_decode_search_results(&p, out, 1, &n, &trunc) == OCW_OK);
        CHECK(n == 1 && out[0].action == 1 && trunc == 0);
    }
}

static void test_reaction_frames(void) {
    {
        ocw_react in = { 7, 1001, ocw_slice_str("\xF0\x9F\x91\x8D"), OCW_REACT_ADD };
        ROUNDTRIP(ocw_encode_react(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_REACT, h, p);
        ocw_react out;
        CHECK(ocw_decode_react(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.message_id == 1001 && out.op == OCW_REACT_ADD);
        CHECK(slice_eq_str(out.emoji, "\xF0\x9F\x91\x8D"));
    }
    {
        ocw_reaction_updated in = { 1001, 7, 42, ocw_slice_str(":tada:"), OCW_REACT_ADD, 3 };
        ROUNDTRIP(ocw_encode_reaction_updated(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_REACTION_UPDATED, h, p);
        ocw_reaction_updated out;
        CHECK(ocw_decode_reaction_updated(&p, &out) == OCW_OK);
        CHECK(out.message_id == 1001 && out.channel_id == 7 && out.user_id == 42);
        CHECK(slice_eq_str(out.emoji, ":tada:") && out.op == OCW_REACT_ADD && out.count == 3);
    }
    {
        ocw_list_reactions in = { 7, 1001 };
        ROUNDTRIP(ocw_encode_list_reactions(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_REACTIONS, h, p);
        ocw_list_reactions out;
        CHECK(ocw_decode_list_reactions(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.message_id == 1001);
    }
    {
        ocw_reaction_entry ents[2] = {
            { ocw_slice_str(":+1:"),   5 },
            { ocw_slice_str(":tada:"), 9 },
        };
        ocw_reactions in = { 1001, 2, ents };
        ROUNDTRIP(ocw_encode_reactions(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_REACTIONS, h, p);
        ocw_reaction_entry out[2]; uint16_t n = 0; uint64_t mid = 0;
        CHECK(ocw_decode_reactions(&p, out, 2, &n, &mid) == OCW_OK);
        CHECK(mid == 1001 && n == 2);
        CHECK(slice_eq_str(out[0].emoji, ":+1:") && out[0].user_id == 5);
        CHECK(slice_eq_str(out[1].emoji, ":tada:") && out[1].user_id == 9);
    }
}

static void test_channel_frames(void) {
    {
        ocw_create_channel in = { ocw_slice_str("engineering"), 0, ocw_slice_str("Builds and releases"), ocw_slice_str("Where we ship from.") };
        ROUNDTRIP(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CREATE_CHANNEL, h, p);
        ocw_create_channel out;
        CHECK(ocw_decode_create_channel(&p, &out) == OCW_OK);
        CHECK(slice_eq_str(out.name, "engineering") && out.is_public == 0);
        CHECK(slice_eq_str(out.topic, "Builds and releases") && slice_eq_str(out.description, "Where we ship from."));
    }
    {   /* without them: both empty (63) */
        ocw_create_channel in = { ocw_slice_str("ops"), 1, {0}, {0} };
        ROUNDTRIP(ocw_encode_create_channel(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CREATE_CHANNEL, h, p);
        ocw_create_channel out;
        CHECK(ocw_decode_create_channel(&p, &out) == OCW_OK && out.topic.len == 0 && out.description.len == 0);
    }
    {
        ocw_channel_info in = { .channel_id = 5, .kind = OCW_CHANNEL_KIND,
                               .name = ocw_slice_str("engineering"),
                               .is_public = 0, .joined = 1,
                               .created_at = 1751200500000ull, .peer_id = 0, .post_policy = OCW_POST_MANAGERS };
        ROUNDTRIP(ocw_encode_channel_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CHANNEL_INFO, h, p);
        ocw_channel_info out;
        CHECK(ocw_decode_channel_info(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 5 && out.kind == OCW_CHANNEL_KIND);
        CHECK(slice_eq_str(out.name, "engineering"));
        CHECK(out.is_public == 0 && out.joined == 1 && out.created_at == 1751200500000ull);
        CHECK(out.post_policy == OCW_POST_MANAGERS);   /* 71 */
    }
    {
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_list_channels(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
        ocw_header h; ocw_rbuf p;
        CHECK(ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK);
        CHECK(h.msg_type == OCW_MSG_LIST_CHANNELS);
        CHECK(ocw_decode_list_channels(&p) == OCW_OK);
    }
    {
        ocw_channel_list_entry ents[2] = {
            { .channel_id = 1, .name = ocw_slice_str("general"),
              .is_public = 1, .joined = 1, .kind = OCW_CHANNEL_KIND, .call_policy = OCW_CALLS_NOBODY, .hidden_tabs = OCW_TAB_PINS },
            { .channel_id = 9, .name = ocw_slice_str(""),
              .is_public = 0, .joined = 1, .kind = OCW_CHANNEL_KIND_DM },
        };
        ents[0].post_policy = OCW_POST_MANAGERS;
        ents[0].member_count = 40;
        ents[1].closed = 1;
        ocw_channel_list in = { 2, ents };
        ROUNDTRIP(ocw_encode_channel_list(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CHANNEL_LIST, h, p);
        ocw_channel_list_entry out[2]; uint16_t n = 0;
        CHECK(ocw_decode_channel_list(&p, out, 2, &n) == OCW_OK);
        CHECK(n == 2);
        CHECK(out[0].call_policy == OCW_CALLS_NOBODY && out[1].call_policy == OCW_CALLS_EVERYONE);
        CHECK(out[0].hidden_tabs == OCW_TAB_PINS && out[1].hidden_tabs == 0);
        CHECK(out[0].member_count == 40 && out[1].member_count == 0);   /* since 92 */
        CHECK(out[0].channel_id == 1 && slice_eq_str(out[0].name, "general") && out[0].kind == OCW_CHANNEL_KIND);
        CHECK(out[1].channel_id == 9 && out[1].joined == 1 && out[1].kind == OCW_CHANNEL_KIND_DM);
        CHECK(out[0].post_policy == OCW_POST_MANAGERS && out[1].post_policy == OCW_POST_EVERYONE);   /* 56, both strides */
        CHECK(out[0].closed == 0 && out[1].closed == 1);   /* 56, both strides */
    }
    {   /* A DM closed, and the word of it (73). */
        ocw_set_closed a = { 9, 1 }, b;
        ROUNDTRIP(ocw_encode_set_closed(&w, OCW_PROTOCOL_VERSION, &a), OCW_MSG_SET_CLOSED, h, p);
        CHECK(ocw_decode_set_closed(&p, &b) == OCW_OK && b.channel_id == 9 && b.closed == 1);
    }
    {
        ocw_set_closed a = { 9, 0 }, b;
        ROUNDTRIP(ocw_encode_conversation_closed(&w, OCW_PROTOCOL_VERSION, &a), OCW_MSG_CONVERSATION_CLOSED, h, p);
        CHECK(ocw_decode_set_closed(&p, &b) == OCW_OK && b.channel_id == 9 && b.closed == 0);
    }
    {
        ocw_open_dm in = { 42 };
        ROUNDTRIP(ocw_encode_open_dm(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_OPEN_DM, h, p);
        ocw_open_dm out;
        CHECK(ocw_decode_open_dm(&p, &out) == OCW_OK);
        CHECK(out.user_id == 42);
    }
    {
        ocw_channel_ref in = { 5 };
        ROUNDTRIP(ocw_encode_join_channel(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_JOIN_CHANNEL, h, p);
        ocw_channel_ref out;
        CHECK(ocw_decode_join_channel(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 5);
    }
    {
        ocw_channel_ref in = { 5 };
        ROUNDTRIP(ocw_encode_leave_channel(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LEAVE_CHANNEL, h, p);
        ocw_channel_ref out;
        CHECK(ocw_decode_leave_channel(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 5);
    }
    {
        ocw_channel_member_op in = { 5, 42 };
        ROUNDTRIP(ocw_encode_invite_to_channel(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_INVITE_TO_CHANNEL, h, p);
        ocw_channel_member_op out;
        CHECK(ocw_decode_invite_to_channel(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 5 && out.user_id == 42);
    }
    {
        ocw_channel_member_op in = { 5, 42 };
        ROUNDTRIP(ocw_encode_remove_from_channel(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_REMOVE_FROM_CHANNEL, h, p);
        ocw_channel_member_op out;
        CHECK(ocw_decode_remove_from_channel(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 5 && out.user_id == 42);
    }
}

static void test_admin_frames(void) {
    {
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_list_users(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
        ocw_header h; ocw_rbuf p;
        CHECK(ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK);
        CHECK(h.msg_type == OCW_MSG_LIST_USERS);
        CHECK(ocw_decode_list_users(&p) == OCW_OK);
    }
    {
        ocw_user_list_entry ents[2] = {
            { .user_id = 1, .role = OCW_ROLE_OWNER,  .disabled = 0,
              .email = ocw_slice_str("a@x.io"), .display_name = ocw_slice_str("Alice") },
            { .user_id = 2, .role = OCW_ROLE_MEMBER, .disabled = 1,
              .email = ocw_slice_str(""),       .display_name = ocw_slice_str("Bob") },
        };
        ocw_user_list in = { 2, ents };
        ROUNDTRIP(ocw_encode_user_list(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_USER_LIST, h, p);
        ocw_user_list_entry out[2]; uint16_t n = 0;
        CHECK(ocw_decode_user_list(&p, out, 2, &n) == OCW_OK);
        CHECK(n == 2);
        CHECK(out[0].user_id == 1 && out[0].role == OCW_ROLE_OWNER && out[0].disabled == 0);
        CHECK(slice_eq_str(out[0].email, "a@x.io") && slice_eq_str(out[0].display_name, "Alice"));
        CHECK(out[1].user_id == 2 && out[1].disabled == 1 && slice_eq_str(out[1].display_name, "Bob"));
    }
    {
        /* The roster's profile fields (REQ-240/289), on a REPEATED list — so the
         * second entry is the one that matters: a field added to the entry
         * shifts everything after the first, and only reading entry [1] back
         * proves the encoder and decoder agree about the stride. */
        ocw_user_list_entry ents[2] = {
            { 1, OCW_ROLE_OWNER,  0, ocw_slice_str("a@x.io"), ocw_slice_str("Alice"), 9,
              ocw_slice_str("Principal Engineer"), ocw_slice_str("America/New_York"),
              ocw_slice_str("\xf0\x9f\x8c\xb4"), ocw_slice_str("On holiday"),
              ocw_slice_str("Alice Liddell"), ocw_slice_str("she/her"), ocw_slice_str("expr-voice-2-f"), 0,
              1000, 2000, ocw_slice_str("Back on the 3rd"), 0, ocw_slice_str("AL-iss LID-ell") },
            /* Every string empty, which is the common case and the one where an
             * off-by-one in the stride is easiest to miss. */
            { 2, OCW_ROLE_MEMBER, 0, ocw_slice_str(""), ocw_slice_str("Bob"), 0,
              ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(""),
              ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(""), OCW_USER_SYSTEM,
              0, 0, ocw_slice_str(""), 1751200500000ull, ocw_slice_str("") },
        };
        ocw_user_list in = { 2, ents };
        ROUNDTRIP(ocw_encode_user_list(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_USER_LIST, h, p);
        ocw_user_list_entry out[2]; uint16_t n = 0;
        CHECK(ocw_decode_user_list(&p, out, 2, &n) == OCW_OK);
        CHECK(n == 2);
        CHECK(slice_eq_str(out[0].full_name, "Alice Liddell"));
        CHECK(slice_eq_str(out[0].pronouns, "she/her"));
        CHECK(slice_eq_str(out[0].title, "Principal Engineer"));
        CHECK(out[1].user_id == 2 && slice_eq_str(out[1].display_name, "Bob"));
        CHECK(out[0].last_seen == 0 && out[1].last_seen == 1751200500000ull);   /* 69, on the second entry: the stride */
        CHECK(slice_eq_str(out[0].voice_id, "expr-voice-2-f"));
        CHECK(out[1].full_name.len == 0 && out[1].pronouns.len == 0 && out[1].voice_id.len == 0);
        /* The workspace's own sender is marked, on the entry after the first. */
        CHECK(out[0].flags == 0 && out[1].flags == OCW_USER_SYSTEM);
        /* Out of office, appended in protocol 41, read back on both entries. */
        CHECK(out[0].ooo_start == 1000 && out[0].ooo_end == 2000 && slice_eq_str(out[0].ooo_message, "Back on the 3rd"));
        CHECK(out[1].ooo_start == 0 && out[1].ooo_end == 0 && out[1].ooo_message.len == 0);
        /* How the name is said, appended in protocol 86. */
        CHECK(slice_eq_str(out[0].pronunciation, "AL-iss LID-ell") && out[1].pronunciation.len == 0);
    }
    {
        /* READ_RECEIPTS (REQ-090): set, ask, and nothing past ask. */
        ocw_read_receipts in = { 0 }, out;
        ROUNDTRIP(ocw_encode_read_receipts(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_READ_RECEIPTS, h, p);
        CHECK(ocw_decode_read_receipts(&p, &out) == OCW_OK && out.share == 0);
    }
    {
        ocw_read_receipts in = { OCW_RECEIPTS_ASK }, out;
        ROUNDTRIP(ocw_encode_read_receipts(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_READ_RECEIPTS, h, p);
        CHECK(ocw_decode_read_receipts(&p, &out) == OCW_OK && out.share == OCW_RECEIPTS_ASK);
    }
    {
        ocw_read_receipts in = { 3 }, out;
        ROUNDTRIP(ocw_encode_read_receipts(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_READ_RECEIPTS, h, p);
        CHECK(ocw_decode_read_receipts(&p, &out) == OCW_E_MALFORMED);
    }
    {
        /* SET_PROFILE — the whole screen in one frame, at its own opcode. It
         * shared 0x0070 with SET_PRESENCE, where the dispatch chain reached
         * presence first and this frame could not be delivered at all. */
        ocw_set_profile in = { ocw_slice_str("Alice Liddell"), ocw_slice_str("Principal Engineer"),
                              ocw_slice_str("she/her"), ocw_slice_str("+1 555 0100"),
                              ocw_slice_str("America/New_York"), ocw_slice_str("expr-voice-3-m"),
                              ocw_slice_str("AL-iss LID-ell") };
        ROUNDTRIP(ocw_encode_set_profile(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_PROFILE, h, p);
        CHECK(h.msg_type != OCW_MSG_SET_PRESENCE);
        ocw_set_profile out;
        CHECK(ocw_decode_set_profile(&p, &out) == OCW_OK);
        CHECK(slice_eq_str(out.full_name, "Alice Liddell"));
        CHECK(slice_eq_str(out.title, "Principal Engineer"));
        CHECK(slice_eq_str(out.pronouns, "she/her"));
        CHECK(slice_eq_str(out.phone, "+1 555 0100"));
        CHECK(slice_eq_str(out.timezone, "America/New_York"));
        CHECK(slice_eq_str(out.voice_id, "expr-voice-3-m"));
        CHECK(slice_eq_str(out.pronunciation, "AL-iss LID-ell"));
    }
    {
        /* Every field empty: clearing the profile is a thing a user does, and
         * an all-empty frame must survive the round trip rather than truncate. */
        ocw_set_profile in = { ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(""),
                              ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str(""), ocw_slice_str("") };
        ROUNDTRIP(ocw_encode_set_profile(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_PROFILE, h, p);
        ocw_set_profile out;
        CHECK(ocw_decode_set_profile(&p, &out) == OCW_OK);
        CHECK(out.full_name.len == 0 && out.title.len == 0 && out.pronouns.len == 0);
        CHECK(out.phone.len == 0 && out.timezone.len == 0 && out.voice_id.len == 0 && out.pronunciation.len == 0);
    }
    {
        /* PROFILE_INFO carries phone, which USER_LIST deliberately does not. */
        ocw_profile_info in;
        memset(&in, 0, sizeof in);
        in.user_id = 4; in.display_name = ocw_slice_str("Alice");
        in.email = ocw_slice_str("a@x.io");
        in.status_emoji = ocw_slice_str(""); in.status_text = ocw_slice_str("");
        in.title = ocw_slice_str("Principal Engineer");
        in.timezone = ocw_slice_str("America/New_York");
        in.avatar_id = 11; in.role = OCW_ROLE_ADMIN;
        in.full_name = ocw_slice_str("Alice Liddell");
        in.pronouns = ocw_slice_str("she/her");
        in.phone = ocw_slice_str("+1 555 0100");
        in.voice_id = ocw_slice_str("expr-voice-5-f");
        in.ooo_start = 1700000000000ull; in.ooo_end = 1700600000000ull;
        in.ooo_message = ocw_slice_str("Back Monday");
        in.pronunciation = ocw_slice_str("AL-iss");
        ROUNDTRIP(ocw_encode_profile_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PROFILE_INFO, h, p);
        ocw_profile_info out;
        CHECK(ocw_decode_profile_info(&p, &out) == OCW_OK);
        CHECK(out.ooo_start == 1700000000000ull && out.ooo_end == 1700600000000ull &&
              slice_eq_str(out.ooo_message, "Back Monday"));
        CHECK(out.user_id == 4 && out.avatar_id == 11 && out.role == OCW_ROLE_ADMIN);
        CHECK(slice_eq_str(out.full_name, "Alice Liddell"));
        CHECK(slice_eq_str(out.pronouns, "she/her"));
        CHECK(slice_eq_str(out.phone, "+1 555 0100"));
        CHECK(slice_eq_str(out.voice_id, "expr-voice-5-f"));
        CHECK(slice_eq_str(out.pronunciation, "AL-iss"));
    }
    {
        ocw_set_role in = { 7, OCW_ROLE_ADMIN };
        ROUNDTRIP(ocw_encode_set_role(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_ROLE, h, p);
        ocw_set_role out;
        CHECK(ocw_decode_set_role(&p, &out) == OCW_OK);
        CHECK(out.user_id == 7 && out.role == OCW_ROLE_ADMIN);
    }
    {
        ocw_invite_user in = { OCW_ROLE_ADMIN, ocw_slice_str("pat@acme.example"), 1 };
        ROUNDTRIP(ocw_encode_invite_user(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_INVITE_USER, h, p);
        ocw_invite_user out;
        CHECK(ocw_decode_invite_user(&p, &out) == OCW_OK);
        CHECK(out.role == OCW_ROLE_ADMIN);
        CHECK(slice_eq_str(out.email, "pat@acme.example"));
        CHECK(out.uses == 1);
    }
    {
        /* A link to share: how many may use it travels, 0 for no limit. */
        ocw_invite_user shared = { OCW_ROLE_MEMBER, { NULL, 0 }, 0 }, out;
        ROUNDTRIP(ocw_encode_invite_user(&w, OCW_PROTOCOL_VERSION, &shared), OCW_MSG_INVITE_USER, h, p);
        CHECK(ocw_decode_invite_user(&p, &out) == OCW_OK && out.uses == 0 && out.email.len == 0);
    }
    {
        /* What an invite can be bound to: the daemon refuses anything else, and
         * a client asks the same question before it sends. */
        static const char *const GOOD[] = { "pat@acme.example", "Pat.O+x@mail.acme.co.uk",
                                            "a@b.io", "l\xc3\xa9" "a@caf\xc3\xa9" ".example" };
        static const char *const BAD[] = { "", "bad@", "@acme.example", "pat", "pat@acme",
                                           "pat@@acme.example", "pat@acme..example",
                                           "pat@.acme.example", "pat@acme.example.",
                                           "p at@acme.example", "pat@acme example.com",
                                           "<pat@acme.example>", "a,b@acme.example",
                                           "pat@acme_example.com" };
        for (size_t i = 0; i < sizeof GOOD / sizeof GOOD[0]; i++) CHECK(ocw_email_plausible(GOOD[i]));
        for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) CHECK(!ocw_email_plausible(BAD[i]));
        CHECK(!ocw_email_plausible(NULL));
        char longest[300];
        memset(longest, 'a', 64); longest[64] = '@';
        memset(longest + 65, 'b', 185); memcpy(longest + 250, ".com", 5);  /* 254 bytes */
        CHECK(strlen(longest) == 254 && ocw_email_plausible(longest));
        memcpy(longest + 250, ".comm", 6);
        CHECK(!ocw_email_plausible(longest));                              /* 255 */
        char local65[80];
        memset(local65, 'a', 65); memcpy(local65 + 65, "@acme.example", 14);
        CHECK(!ocw_email_plausible(local65));
    }
    {
        ocw_remove_user in = { 42 };
        ROUNDTRIP(ocw_encode_remove_user(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_REMOVE_USER, h, p);
        ocw_remove_user out;
        CHECK(ocw_decode_remove_user(&p, &out) == OCW_OK);
        CHECK(out.user_id == 42);
    }
    {   /* A local account's own address. */
        ocw_set_email in = { ocw_slice_str("kim@acme.example") };
        ROUNDTRIP(ocw_encode_set_email(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_EMAIL, h, p);
        ocw_set_email out;
        CHECK(ocw_decode_set_email(&p, &out) == OCW_OK && out.email.len == 16 &&
              memcmp(out.email.ptr, "kim@acme.example", 16) == 0);
    }
    {   /* One of your sessions signed out (REQ-182). */
        ocw_revoke_session in = { 77 };
        ROUNDTRIP(ocw_encode_revoke_session(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_REVOKE_SESSION, h, p);
        ocw_revoke_session out;
        CHECK(ocw_decode_revoke_session(&p, &out) == OCW_OK && out.session_id == 77);
    }
    {   /* A message folded away, and the word to my other devices. */
        ocw_set_collapsed in = { 4242, 1 };
        ROUNDTRIP(ocw_encode_set_collapsed(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_COLLAPSED, h, p);
        ocw_set_collapsed out;
        CHECK(ocw_decode_set_collapsed(&p, &out) == OCW_OK && out.message_id == 4242 && out.on == 1);
    }
    {
        ocw_set_collapsed in = { 4242, 0 };
        ROUNDTRIP(ocw_encode_collapsed_updated(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_COLLAPSED_UPDATED, h, p);
        ocw_set_collapsed out = { 0, 9 };
        CHECK(ocw_decode_set_collapsed(&p, &out) == OCW_OK && out.message_id == 4242 && out.on == 0);
    }
    {   /* Jump to a date: asked in a thread, and answered. */
        ocw_find_at_time in = { 31, 4400, 1746230400000ull };
        ROUNDTRIP(ocw_encode_find_at_time(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FIND_AT_TIME, h, p);
        ocw_find_at_time out;
        CHECK(ocw_decode_find_at_time(&p, &out) == OCW_OK && out.channel_id == 31 &&
              out.parent_id == 4400 && out.at_ms == 1746230400000ull);
    }
    {
        ocw_found_at_time in = { 31, 0, 5150, 1746300000000ull, 0 };
        ROUNDTRIP(ocw_encode_found_at_time(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FOUND_AT_TIME, h, p);
        ocw_found_at_time out;
        CHECK(ocw_decode_found_at_time(&p, &out) == OCW_OK && out.channel_id == 31 && out.parent_id == 0 &&
              out.message_id == 5150 && out.server_time == 1746300000000ull && out.exact == 0);
        frame[w.len - 1] = 2;   /* `exact` is a yes or a no */
        CHECK(ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK);
        CHECK(ocw_decode_found_at_time(&p, &out) == OCW_E_MALFORMED);
    }
    {   /* A message moved (REQ-053): asked for, into a thread, leaving a line. */
        ocw_move_message in = { 5150, 31, 4400, 1 };
        ROUNDTRIP(ocw_encode_move_message(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MOVE_MESSAGE, h, p);
        ocw_move_message out;
        CHECK(ocw_decode_move_message(&p, &out) == OCW_OK && out.message_id == 5150 &&
              out.dest_channel_id == 31 && out.dest_parent_id == 4400 && out.leave_marker == 1);
        /* The marker is a yes or a no: anything else is refused. */
        frame[w.len - 1] = 2;
        CHECK(ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK);
        CHECK(ocw_decode_move_message(&p, &out) == OCW_E_MALFORMED);
    }
    {   /* ...and told to both channels' readers. */
        ocw_message_moved in = { 5150, 30, 31, 0, 4 };
        ROUNDTRIP(ocw_encode_message_moved(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MESSAGE_MOVED, h, p);
        ocw_message_moved out;
        CHECK(ocw_decode_message_moved(&p, &out) == OCW_OK && out.message_id == 5150 &&
              out.from_channel == 30 && out.to_channel == 31 && out.to_parent == 0 && out.count == 4);
    }
    {   /* A snippet (REQ-226): marked with its title, language and searchable text... */
        ocw_attach_media_set in; memset(&in, 0, sizeof in);
        in.attachment_id = 81; in.media_kind = OCW_MEDIA_SNIPPET;
        in.title = ocw_slice_str("deploy.sh"); in.language = ocw_slice_str("shell");
        in.text = ocw_slice_str("echo hi\n");
        ROUNDTRIP(ocw_encode_attach_media_set(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_ATTACH_MEDIA_SET, h, p);
        ocw_attach_media_set out;
        CHECK(ocw_decode_attach_media_set(&p, &out) == OCW_OK && out.attachment_id == 81 &&
              out.media_kind == OCW_MEDIA_SNIPPET && out.duration_ms == 0 && out.poster_id == 0);
        CHECK(slice_eq_str(out.title, "deploy.sh") && slice_eq_str(out.language, "shell") &&
              slice_eq_str(out.text, "echo hi\n"));
    }
    {   /* An audio clip (REQ-273): its duration alone, marked and on a message. */
        ocw_attach_media_set in; memset(&in, 0, sizeof in);
        in.attachment_id = 83; in.media_kind = OCW_MEDIA_AUDIO_CLIP; in.duration_ms = 42000;
        ROUNDTRIP(ocw_encode_attach_media_set(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_ATTACH_MEDIA_SET, h, p);
        ocw_attach_media_set out;
        CHECK(ocw_decode_attach_media_set(&p, &out) == OCW_OK && out.attachment_id == 83 &&
              out.media_kind == OCW_MEDIA_AUDIO_CLIP && out.duration_ms == 42000 && out.poster_id == 0 && out.width == 0);
    }
    {
        ocw_broadcast in = { 5, 3, 42, 999, 0, ocw_slice_str(""), 0, {{0}}, {0}, 0, 0, 0, {0}, {0} };
        in.n_attach = 2;
        in.attach[0].id = 83; in.attach[0].filename = ocw_slice_str("audio-clip.m4a");
        in.attach[0].mime = ocw_slice_str("audio/mp4"); in.attach[0].size = 9000;
        in.attach[0].media_kind = OCW_MEDIA_AUDIO_CLIP; in.attach[0].duration_ms = 42000;
        in.attach[1].id = 84; in.attach[1].filename = ocw_slice_str("a.txt");
        in.attach[1].mime = ocw_slice_str("text/plain"); in.attach[1].size = 1;
        ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK && out.n_attach == 2 &&
              out.attach[0].media_kind == OCW_MEDIA_AUDIO_CLIP && out.attach[0].duration_ms == 42000 &&
              out.attach[0].poster_id == 0 && out.attach[1].id == 84 && out.attach[1].media_kind == OCW_MEDIA_NONE);
    }
    {   /* As much text as the index takes goes, and round-trips; a byte more is refused. */
        static char big[OCW_SNIPPET_INDEX_MAX + 1];
        memset(big, 'a', sizeof big);
        ocw_attach_media_set in; memset(&in, 0, sizeof in);
        in.attachment_id = 82; in.media_kind = OCW_MEDIA_SNIPPET;
        in.title = ocw_slice_str("big.txt"); in.language = ocw_slice_str("");
        in.text = (ocw_slice){ (const uint8_t *)big, OCW_SNIPPET_INDEX_MAX };
        ROUNDTRIP(ocw_encode_attach_media_set(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_ATTACH_MEDIA_SET, h, p);
        ocw_attach_media_set out;
        CHECK(ocw_decode_attach_media_set(&p, &out) == OCW_OK && out.text.len == OCW_SNIPPET_INDEX_MAX);
        in.text.len = OCW_SNIPPET_INDEX_MAX + 1;
        ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_attach_media_set(&w, OCW_PROTOCOL_VERSION, &in) != OCW_OK);
    }
    {   /* ...and carried on a message with them, beside an ordinary file. */
        ocw_broadcast in = { 5, 3, 42, 999, 0, ocw_slice_str(""), 0, {{0}}, {0}, 0, 0, 0, {0}, {0} };
        in.n_attach = 2;
        in.attach[0].id = 81; in.attach[0].filename = ocw_slice_str("deploy.sh.txt");
        in.attach[0].mime = ocw_slice_str("text/plain"); in.attach[0].size = 8;
        in.attach[0].media_kind = OCW_MEDIA_SNIPPET;
        in.attach[0].title = ocw_slice_str("deploy.sh"); in.attach[0].language = ocw_slice_str("shell");
        in.attach[1].id = 82; in.attach[1].filename = ocw_slice_str("a.txt");
        in.attach[1].mime = ocw_slice_str("text/plain"); in.attach[1].size = 1;
        ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK && out.n_attach == 2);
        CHECK(out.attach[0].media_kind == OCW_MEDIA_SNIPPET && slice_eq_str(out.attach[0].title, "deploy.sh") &&
              slice_eq_str(out.attach[0].language, "shell"));
        CHECK(out.attach[1].id == 82 && out.attach[1].media_kind == OCW_MEDIA_NONE && out.attach[1].title.len == 0);
    }
    {   /* A removed member brought back (REQ-033). */
        ocw_enable_user in = { 43 };
        ROUNDTRIP(ocw_encode_enable_user(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_ENABLE_USER, h, p);
        ocw_enable_user out;
        CHECK(ocw_decode_enable_user(&p, &out) == OCW_OK && out.user_id == 43);
    }
    {   /* A member's whole profile, 0 for mine (GET_PROFILE). */
        ocw_get_profile in = { 0 };
        ROUNDTRIP(ocw_encode_get_profile(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_GET_PROFILE, h, p);
        ocw_get_profile out = { 9 };
        CHECK(ocw_decode_get_profile(&p, &out) == OCW_OK && out.user_id == 0);
    }
    {   /* ...and someone else's. */
        ocw_get_profile in = { 77 };
        ROUNDTRIP(ocw_encode_get_profile(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_GET_PROFILE, h, p);
        ocw_get_profile out;
        CHECK(ocw_decode_get_profile(&p, &out) == OCW_OK && out.user_id == 77);
    }
    {   /* An administrator's reset of a local account, and its link's token (AUTH.md §2). */
        ocw_reset_credential in = { 42, 1 };
        ROUNDTRIP(ocw_encode_reset_credential(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_RESET_CREDENTIAL, h, p);
        ocw_reset_credential out;
        CHECK(ocw_decode_reset_credential(&p, &out) == OCW_OK && out.user_id == 42 && out.clear_factors == 1);
    }
    {
        ocw_credential_reset cin = { 42, ocw_slice_str("abcdef0123") };
        ROUNDTRIP(ocw_encode_credential_reset(&w, OCW_PROTOCOL_VERSION, &cin), OCW_MSG_CREDENTIAL_RESET, h, p);
        ocw_credential_reset cout;
        CHECK(ocw_decode_credential_reset(&p, &cout) == OCW_OK && cout.user_id == 42 &&
              cout.token.len == 10 && memcmp(cout.token.ptr, "abcdef0123", 10) == 0);
    }
    {
        ocw_user_updated in = { 42, OCW_ROLE_MEMBER, 1 };
        ROUNDTRIP(ocw_encode_user_updated(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_USER_UPDATED, h, p);
        ocw_user_updated out;
        CHECK(ocw_decode_user_updated(&p, &out) == OCW_OK);
        CHECK(out.user_id == 42 && out.role == OCW_ROLE_MEMBER && out.disabled == 1);
    }
    {
        uint8_t tok[OCW_INVITE_TOKEN_LEN];
        for (int i = 0; i < (int)OCW_INVITE_TOKEN_LEN; i++) tok[i] = (uint8_t)(i + 3);
        ocw_invite_created in = { { tok, OCW_INVITE_TOKEN_LEN }, OCW_ROLE_MEMBER, 1751200500000ull, 25 };
        ROUNDTRIP(ocw_encode_invite_created(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_INVITE_CREATED, h, p);
        ocw_invite_created out;
        CHECK(ocw_decode_invite_created(&p, &out) == OCW_OK);
        CHECK(out.token.len == OCW_INVITE_TOKEN_LEN && out.token.ptr[0] == 3);
        CHECK(out.role == OCW_ROLE_MEMBER && out.expires_at == 1751200500000ull && out.uses == 25);
    }
    {
        /* INVITE_LIST entries carry how many may use each and how many have. */
        ocw_invite_entry in[2] = { { 7, OCW_ROLE_MEMBER, 0, 1751200500000ull, 1, 1, 0 },
                                  { 8, OCW_ROLE_MEMBER, 0, 1751200600000ull, 1, 0, 3 } };
        ocw_invite_list l = { 2, in };
        ROUNDTRIP(ocw_encode_invite_list(&w, OCW_PROTOCOL_VERSION, &l), OCW_MSG_INVITE_LIST, h, p);
        ocw_invite_entry out[2]; uint16_t n = 0;
        CHECK(ocw_decode_invite_list(&p, out, 2, &n) == OCW_OK && n == 2);
        CHECK(out[0].invite_id == 7 && out[0].uses == 1 && out[0].used == 0);
        CHECK(out[1].invite_id == 8 && out[1].uses == 0 && out[1].used == 3 &&
              out[1].expires_at == 1751200600000ull && out[1].created_by == 1);
    }
}

/* A test harness's barrier (54): the token crosses both ways intact, and a
 * frame cut short is refused. */
static void test_sync_frames(void) {
    CHECK(OCW_PROTOCOL_VERSION >= 54);
    {
        ocw_sync in = { 0xA1B2C3D4E5F60718ull };
        ROUNDTRIP(ocw_encode_sync(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SYNC, h, p);
        ocw_sync out = { 0 };
        CHECK(ocw_decode_sync(&p, &out) == OCW_OK && out.token == in.token);
    }
    {
        ocw_sync in = { 42 };
        ROUNDTRIP(ocw_encode_sync_done(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SYNC_DONE, h, p);
        ocw_sync out = { 0 };
        CHECK(ocw_decode_sync(&p, &out) == OCW_OK && out.token == 42);
    }
    {
        ocw_sync in = { 7 };
        uint8_t fr[64];
        ocw_wbuf w2; ocw_wbuf_init(&w2, fr, sizeof fr);
        CHECK(ocw_encode_sync(&w2, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
        ocw_header h2; ocw_rbuf p2; ocw_sync out;
        CHECK(ocw_parse_frame(fr, w2.len, &h2, &p2) == OCW_OK);
        p2.len -= 1;
        CHECK(ocw_decode_sync(&p2, &out) == OCW_E_MALFORMED);
    }
}

/* A test harness's clock (55): the token and the advance cross intact, the
 * answer carries the token back, and a frame cut short is refused. */
/* Several addresses at once (Invite people): split, repeats dropped, a named
 * one read, a bad piece named, more than the most said. */
static void test_invite_addresses(void) {
    char out[50][256], bad[64];
    int n = ocw_invite_addresses("a@example.test, b@example.test; A@example.test\nDana Lee <d@example.test>", out, 50, bad, sizeof bad);
    CHECK(n == 3 && !strcmp(out[0], "a@example.test") && !strcmp(out[1], "b@example.test") && !strcmp(out[2], "d@example.test"));
    CHECK(ocw_invite_addresses(" ,; \n", out, 50, bad, sizeof bad) == 0);
    CHECK(ocw_invite_addresses("a@example.test, not-an-address", out, 50, bad, sizeof bad) == -1 && !strcmp(bad, "not-an-address"));
    char many[51 * 24] = "";
    for (int i = 0; i < 51; i++) { char one[32]; snprintf(one, sizeof one, "p%d@example.test,", i); strcat(many, one); }
    CHECK(ocw_invite_addresses(many, out, 50, bad, sizeof bad) == 51);
    CHECK(ocw_invite_addresses("one@example.test", out, 50, bad, sizeof bad) == 1 && !strcmp(out[0], "one@example.test"));
}

/* Search exclusions (56): one set and the list, and a list too long refused. */
static void test_search_exclude_frames(void) {
    ocw_wbuf w; ocw_header h; ocw_rbuf p;
    static uint8_t buf[OCW_MAX_FRAME_SIZE];
    ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_search_exclude in = { 77, 1 }, out = { 0, 0 };
    CHECK(ocw_encode_set_search_exclude(&w, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
    CHECK(ocw_parse_frame(buf, w.len, &h, &p) == OCW_OK && h.msg_type == OCW_MSG_SET_SEARCH_EXCLUDE);
    CHECK(ocw_decode_set_search_exclude(&p, &out) == OCW_OK && out.channel_id == 77 && out.on == 1);
    static const uint64_t ids[3] = { 3, 9, 12 };
    ocw_search_excluded se = { 3, ids };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_search_excluded(&w, OCW_PROTOCOL_VERSION, &se) == OCW_OK);
    CHECK(ocw_parse_frame(buf, w.len, &h, &p) == OCW_OK && h.msg_type == OCW_MSG_SEARCH_EXCLUDED);
    uint64_t got[OCW_MAX_SEARCH_EXCLUDED]; uint16_t n = 0;
    CHECK(ocw_decode_search_excluded(&p, got, &n) == OCW_OK && n == 3 && got[0] == 3 && got[2] == 12);
    ocw_search_excluded big = { (uint16_t)(OCW_MAX_SEARCH_EXCLUDED + 1), ids };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_search_excluded(&w, OCW_PROTOCOL_VERSION, &big) == OCW_E_OVERFLOW);
}

static void test_clock_advance_frames(void) {
    CHECK(OCW_PROTOCOL_VERSION >= 55);
    CHECK(OCW_PROTOCOL_VERSION >= 59);   /* ADD_TO_DM since 59 */
    {
        ocw_add_to_dm in = { 77, OCW_DM_HISTORY_FROM_NOW, 2, { 5, 6 } };
        ROUNDTRIP(ocw_encode_add_to_dm(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_ADD_TO_DM, h, p);
        ocw_add_to_dm out;
        CHECK(ocw_decode_add_to_dm(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 77 && out.history == OCW_DM_HISTORY_FROM_NOW && out.count == 2 && out.user_ids[1] == 6);
    }
    CHECK(OCW_PROTOCOL_VERSION >= 61);   /* profile fields' sections since 61 */
    CHECK(OCW_PROTOCOL_VERSION >= 62);
    CHECK(OCW_PROTOCOL_VERSION >= 63);
    CHECK(OCW_PROTOCOL_VERSION >= 64);
    CHECK(OCW_PROTOCOL_VERSION >= 65);
    CHECK(OCW_PROTOCOL_VERSION >= 66);
    CHECK(OCW_PROTOCOL_VERSION >= 67);
    CHECK(OCW_PROTOCOL_VERSION >= 68);
    CHECK(OCW_PROTOCOL_VERSION >= 69);
    CHECK(OCW_PROTOCOL_VERSION >= 70);
    CHECK(OCW_PROTOCOL_VERSION >= 71);
    CHECK(OCW_PROTOCOL_VERSION >= 72);
    CHECK(OCW_PROTOCOL_VERSION >= 73);
    CHECK(OCW_PROTOCOL_VERSION >= 74);
    CHECK(OCW_PROTOCOL_VERSION >= 75);
    CHECK(OCW_PROTOCOL_VERSION >= 76);
    CHECK(OCW_PROTOCOL_VERSION >= 77);
    CHECK(OCW_PROTOCOL_VERSION >= 78);
    CHECK(OCW_PROTOCOL_VERSION >= 79);
    CHECK(OCW_PROTOCOL_VERSION >= 80);
    CHECK(OCW_PROTOCOL_VERSION >= 81);
    CHECK(OCW_PROTOCOL_VERSION >= 82);
    CHECK(OCW_PROTOCOL_VERSION >= 83);
    CHECK(OCW_PROTOCOL_VERSION >= 84);
    CHECK(OCW_PROTOCOL_VERSION >= 89);
    CHECK(OCW_PROTOCOL_VERSION >= 90);   /* channel feeds since 90 */
    CHECK(OCW_PROTOCOL_VERSION >= 91);   /* FILE_ACCESS since 91 */
    CHECK(OCW_PROTOCOL_VERSION >= 94);   /* EDIT_SNIPPET since 94 */
    {
        ocw_clock_advance_harness in = { 0x1122334455667788ull, 86400000ull };
        ROUNDTRIP(ocw_encode_clock_advance_harness(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CLOCK_ADVANCE, h, p);
        ocw_clock_advance_harness out = { 0, 0 };
        CHECK(ocw_decode_clock_advance_harness(&p, &out) == OCW_OK && out.token == in.token && out.ms == 86400000ull);
    }
    {
        ocw_sync in = { 9 };
        ROUNDTRIP(ocw_encode_clock_advance_done_harness(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CLOCK_ADVANCE_DONE, h, p);
        ocw_sync out = { 0 };
        CHECK(ocw_decode_sync(&p, &out) == OCW_OK && out.token == 9);
    }
    {
        ocw_clock_advance_harness in = { 7, 1000 };
        uint8_t fr[64];
        ocw_wbuf w2; ocw_wbuf_init(&w2, fr, sizeof fr);
        CHECK(ocw_encode_clock_advance_harness(&w2, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
        ocw_header h2; ocw_rbuf p2; ocw_clock_advance_harness out;
        CHECK(ocw_parse_frame(fr, w2.len, &h2, &p2) == OCW_OK);
        p2.len -= 1;
        CHECK(ocw_decode_clock_advance_harness(&p2, &out) == OCW_E_MALFORMED);
    }
}

static void test_search_frames(void) {
    {
        ocw_search in = { .query = ocw_slice_str("deploy pipeline"), .limit = 25 };
        ROUNDTRIP(ocw_encode_search(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEARCH, h, p);
        ocw_search out;
        CHECK(ocw_decode_search(&p, &out) == OCW_OK);
        CHECK(slice_eq_str(out.query, "deploy pipeline") && out.limit == 25);
        CHECK(out.sort == OCW_SEARCH_NEWEST && out.cursor_rank == 0);   /* 0: today's order */
    }
    {   /* The order and the relevance cursor (28): a rank is negative, lower the
         * better match, and crosses the wire as the integer it is. */
        ocw_search in = { .query = ocw_slice_str("deploy"), .limit = 50, .before_id = 990,
                         .sort = OCW_SEARCH_RELEVANCE, .cursor_rank = -4321987 };
        ROUNDTRIP(ocw_encode_search(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEARCH, h, p);
        ocw_search out;
        CHECK(ocw_decode_search(&p, &out) == OCW_OK);
        CHECK(out.sort == OCW_SEARCH_RELEVANCE && out.cursor_rank == -4321987 && out.before_id == 990);
    }
    /* One conversation by id (53, REQ-080): nonzero and 0 cross intact, and a
     * frame cut off before the id is refused rather than read as unscoped. */
    CHECK(OCW_PROTOCOL_VERSION >= 53);   /* a conversation's id since 53 */
    {
        ocw_search in = { .query = ocw_slice_str("deploy"), .limit = 25, .channel_id = 0x1122334455667788ull };
        ROUNDTRIP(ocw_encode_search(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEARCH, h, p);
        ocw_search out;
        CHECK(ocw_decode_search(&p, &out) == OCW_OK && out.channel_id == 0x1122334455667788ull);
        CHECK(slice_eq_str(out.query, "deploy"));
    }
    {
        ocw_search in = { .query = ocw_slice_str("deploy"), .limit = 25 };
        ROUNDTRIP(ocw_encode_search(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEARCH, h, p);
        ocw_search out = { .channel_id = 9 };
        CHECK(ocw_decode_search(&p, &out) == OCW_OK && out.channel_id == 0);
    }
    {
        ocw_search in = { .query = ocw_slice_str("deploy"), .limit = 25, .channel_id = 7 };
        uint8_t fr[256];
        ocw_wbuf w2; ocw_wbuf_init(&w2, fr, sizeof fr);
        CHECK(ocw_encode_search(&w2, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
        ocw_header h2; ocw_rbuf p2; ocw_search out;
        CHECK(ocw_parse_frame(fr, w2.len, &h2, &p2) == OCW_OK);
        p2.len -= 8;                                     /* the id missing */
        CHECK(ocw_decode_search(&p2, &out) == OCW_E_MALFORMED);
    }
    {
        ocw_search_result_entry ents[2] = {
            { 1001, 7, 42, 1751200500000ull, ocw_slice_str("... the deploy ..."), 0, -2500000, 0, 0 },
            /* a line of a call's transcript (CALLS.md §1) */
            { 0,    7, 43, 1751200400000ull, ocw_slice_str("deploy again"), 0, -1250000, 55, 9 },
        };
        ocw_search_results in = { 2, ents, 1 };
        ROUNDTRIP(ocw_encode_search_results(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEARCH_RESULTS, h, p);
        ocw_search_result_entry out[2]; uint16_t n = 0; uint8_t trunc = 0;
        CHECK(ocw_decode_search_results(&p, out, 2, &n, &trunc) == OCW_OK);
        CHECK(n == 2 && trunc == 1);
        CHECK(out[0].message_id == 1001 && out[0].channel_id == 7 && out[0].author_id == 42);
        CHECK(out[0].server_time == 1751200500000ull && slice_eq_str(out[0].snippet, "... the deploy ..."));
        CHECK(out[1].message_id == 0 && slice_eq_str(out[1].snippet, "deploy again"));
        CHECK(out[0].rank == -2500000 && out[1].rank == -1250000);
        CHECK(out[0].call_id == 0 && out[0].line_id == 0 && out[1].call_id == 55 && out[1].line_id == 9);
    }
}

static void test_presence_frames(void) {
    {
        ocw_set_presence in = { OCW_PRESENCE_AWAY };
        ROUNDTRIP(ocw_encode_set_presence(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_PRESENCE, h, p);
        ocw_set_presence out;
        CHECK(ocw_decode_set_presence(&p, &out) == OCW_OK && out.status == OCW_PRESENCE_AWAY);
    }
    {
        ocw_presence_update in = { 42, OCW_PRESENCE_ONLINE, 0 };
        ROUNDTRIP(ocw_encode_presence_update(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PRESENCE_UPDATE, h, p);
        ocw_presence_update out;
        CHECK(ocw_decode_presence_update(&p, &out) == OCW_OK);
        CHECK(out.user_id == 42 && out.status == OCW_PRESENCE_ONLINE && out.dnd == 0);
    }
    {   /* The do-not-disturb FACT rides beside presence (REQ-122/278) — and it
         * is a fact, never an instant: there is nowhere in this frame to put a
         * time, which is the design rather than an omission. */
        ocw_presence_update in = { 42, OCW_PRESENCE_AWAY, 1 };
        ROUNDTRIP(ocw_encode_presence_update(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PRESENCE_UPDATE, h, p);
        ocw_presence_update out;
        CHECK(ocw_decode_presence_update(&p, &out) == OCW_OK);
        CHECK(out.user_id == 42 && out.status == OCW_PRESENCE_AWAY && out.dnd == 1);
    }
    {   /* The connect-time UTC offset (ARCH-103). Signed and not always a whole
         * hour: the negative case is the one that breaks if the field is ever
         * widened or read unsigned, since west of Greenwich is most of the
         * Americas. */
        ocw_set_tz_offset in = { -330 };
        ROUNDTRIP(ocw_encode_set_tz_offset(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_SET_TZ_OFFSET, h, p);
        ocw_set_tz_offset out;
        CHECK(ocw_decode_set_tz_offset(&p, &out) == OCW_OK && out.tz_offset_min == -330);
    }
    {
        ocw_set_tz_offset in = { 840 };            /* UTC+14, the eastmost real one */
        ROUNDTRIP(ocw_encode_set_tz_offset(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_SET_TZ_OFFSET, h, p);
        ocw_set_tz_offset out;
        CHECK(ocw_decode_set_tz_offset(&p, &out) == OCW_OK && out.tz_offset_min == 840);
    }
    {   /* Pausing (REQ-278): minutes from now on the way in, an absolute instant
         * on the way back, and 0 in either direction means "not paused". */
        ocw_set_snooze in = { 30 };
        ROUNDTRIP(ocw_encode_set_snooze(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_SNOOZE, h, p);
        ocw_set_snooze out;
        CHECK(ocw_decode_set_snooze(&p, &out) == OCW_OK && out.minutes == 30);
    }
    {
        ocw_set_snooze in = { 0 };
        ROUNDTRIP(ocw_encode_set_snooze(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_SNOOZE, h, p);
        ocw_set_snooze out;
        CHECK(ocw_decode_set_snooze(&p, &out) == OCW_OK && out.minutes == 0);
    }
    {
        ocw_snooze in = { 1785620669000ull };
        ROUNDTRIP(ocw_encode_snooze(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SNOOZE, h, p);
        ocw_snooze out;
        CHECK(ocw_decode_snooze(&p, &out) == OCW_OK && out.until_ms == 1785620669000ull);
    }
    {
        ocw_typing in = { 7, 500 };   /* in a thread (REQ-121) */
        ROUNDTRIP(ocw_encode_typing(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_TYPING, h, p);
        ocw_typing out;
        CHECK(ocw_decode_typing(&p, &out) == OCW_OK && out.channel_id == 7 && out.thread_root == 500);
    }
    {
        ocw_typing_update in = { 7, 42, 500 };
        ROUNDTRIP(ocw_encode_typing_update(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_TYPING_UPDATE, h, p);
        ocw_typing_update out;
        CHECK(ocw_decode_typing_update(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.user_id == 42 && out.thread_root == 500);
    }
    {
        ocw_typing_update in = { 7, 42, 0 };   /* the main scroll */
        ROUNDTRIP(ocw_encode_typing_update(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_TYPING_UPDATE, h, p);
        ocw_typing_update out;
        CHECK(ocw_decode_typing_update(&p, &out) == OCW_OK && out.thread_root == 0);
    }
}

static void test_notify_frames(void) {
    {
        ocw_set_notify_pref in = { 7, OCW_NOTIFY_MENTIONS };
        ROUNDTRIP(ocw_encode_set_notify_pref(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_NOTIFY_PREF, h, p);
        ocw_set_notify_pref out;
        CHECK(ocw_decode_set_notify_pref(&p, &out) == OCW_OK && out.channel_id == 7 && out.level == OCW_NOTIFY_MENTIONS);
    }
    {   /* The SCHEDULE (REQ-136), which replaced the single window. Its range is
         * the ALLOWED hours, and the offset rides with it because a per-weekday
         * window without one is a window on the wrong day for half the world. */
        ocw_schedule_day days_in[3] = { { 1, 1, 540, 1020 }, { 3, 0, 0, 0 }, { 6, 1, 600, 720 } };
        ocw_schedule in = { OCW_DND_CUSTOM, -480, 480, 1320, 3, days_in };
        ROUNDTRIP(ocw_encode_set_schedule(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_SCHEDULE, h, p);
        ocw_schedule out; ocw_schedule_day days[OCW_SCHEDULE_DAYS];
        CHECK(ocw_decode_schedule(&p, &out, days) == OCW_OK);
        CHECK(out.mode == OCW_DND_CUSTOM && out.tz_offset_min == -480);
        CHECK(out.start_min == 480 && out.end_min == 1320 && out.count == 3);
        CHECK(days[0].weekday == 1 && days[0].start_min == 540 && days[0].end_min == 1020);
        CHECK(days[1].weekday == 3 && days[1].enabled == 0);
        CHECK(days[2].weekday == 6 && days[2].enabled == 1 && days[2].end_min == 720);
    }
    {   /* A NEGATIVE offset is the common case west of Greenwich, so it is the
         * one worth pinning: it travels as two's complement in a u16. */
        ocw_schedule in = { OCW_DND_EVERY_DAY, -330, 480, 1320, 0, NULL };
        ROUNDTRIP(ocw_encode_schedule(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SCHEDULE, h, p);
        ocw_schedule out; ocw_schedule_day days[OCW_SCHEDULE_DAYS];
        CHECK(ocw_decode_schedule(&p, &out, days) == OCW_OK);
        CHECK(out.tz_offset_min == -330 && out.count == 0 && out.mode == OCW_DND_EVERY_DAY);
    }
    {   /* Keywords and priority people (REQ-135), both wholesale replacements. */
        ocw_slice terms_in[2] = { ocw_slice_str("deploy"), ocw_slice_str("release train") };
        ocw_set_keywords in = { 2, terms_in };
        ROUNDTRIP(ocw_encode_set_keywords(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_KEYWORDS, h, p);
        ocw_slice out[8]; uint8_t n = 0;
        CHECK(ocw_decode_set_keywords(&p, out, 8, &n) == OCW_OK && n == 2);
        CHECK(out[0].len == 6 && memcmp(out[0].ptr, "deploy", 6) == 0);
        CHECK(out[1].len == 13 && memcmp(out[1].ptr, "release train", 13) == 0);
    }
    {
        uint64_t people_in[2] = { 7, 9 };
        ocw_set_priority in = { 2, people_in };
        ROUNDTRIP(ocw_encode_set_priority(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_PRIORITY, h, p);
        uint64_t out[8]; uint8_t n = 0;
        CHECK(ocw_decode_set_priority(&p, out, 8, &n) == OCW_OK && n == 2);
        CHECK(out[0] == 7 && out[1] == 9);
    }
    {
        ocw_slice terms_in[1] = { ocw_slice_str("outage") };
        uint64_t people_in[1] = { 42 };
        ocw_alert_prefs in = { 1, terms_in, 1, people_in };
        ROUNDTRIP(ocw_encode_alert_prefs(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_ALERT_PREFS, h, p);
        ocw_slice t[4]; uint8_t nt = 0; uint64_t pe[4]; uint8_t np = 0;
        CHECK(ocw_decode_alert_prefs(&p, t, 4, &nt, pe, 4, &np) == OCW_OK);
        CHECK(nt == 1 && np == 1 && pe[0] == 42);
        CHECK(t[0].len == 6 && memcmp(t[0].ptr, "outage", 6) == 0);
    }
    {
        ROUNDTRIP(ocw_encode_list_notify_prefs(&w, OCW_PROTOCOL_VERSION), OCW_MSG_LIST_NOTIFY_PREFS, h, p);
        CHECK(ocw_decode_list_notify_prefs(&p) == OCW_OK);
    }
    {
        /* REQ-056: a group DM's participant list, and the cap being a REFUSAL rather
         * than a silent clamp — clamping would read the ids from whatever followed
         * and open a conversation with the wrong people in it. */
        ocw_open_group_dm in; memset(&in, 0, sizeof in);
        in.count = 3; in.user_ids[0] = 7; in.user_ids[1] = 9; in.user_ids[2] = 11;
        ROUNDTRIP(ocw_encode_open_group_dm(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_OPEN_GROUP_DM, h, p);
        ocw_open_group_dm out;
        CHECK(ocw_decode_open_group_dm(&p, &out) == OCW_OK && out.count == 3);
        CHECK(out.user_ids[0] == 7 && out.user_ids[1] == 9 && out.user_ids[2] == 11);
    }
    {
        /* The same frame with its COUNT overwritten past the cap. Patched rather than
         * hand-built because oc_frame_begin/end are internal to protocol.c — and the
         * point is the decoder, not the encoder. */
        ocw_open_group_dm in; memset(&in, 0, sizeof in);
        in.count = 1; in.user_ids[0] = 5;
        ocw_wbuf w2; ocw_wbuf_init(&w2, frame, sizeof frame);
        CHECK(ocw_encode_open_group_dm(&w2, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
        ocw_header h2; ocw_rbuf p2;
        CHECK(ocw_parse_frame(frame, w2.len, &h2, &p2) == OCW_OK);
        /* The count is the first payload field; find it by decoding once, then move
         * the read cursor back is not possible — so patch the buffer and re-parse. */
        /* The payload starts after the 8-byte header (length 4, version 2, type 2);
         * the count is its first field, big-endian. */
        frame[8] = 0; frame[9] = 99;
        ocw_header h3; ocw_rbuf p3;
        CHECK(ocw_parse_frame(frame, w2.len, &h3, &p3) == OCW_OK);
        ocw_open_group_dm bad;
        CHECK(ocw_decode_open_group_dm(&p3, &bad) != OCW_OK);
    }
    {
        ocw_set_notify_default in = { OCW_NOTIFY_NONE };            /* REQ-134 */
        ROUNDTRIP(ocw_encode_set_notify_default(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_SET_NOTIFY_DEFAULT, h, p);
        ocw_set_notify_default out;
        CHECK(ocw_decode_set_notify_default(&p, &out) == OCW_OK && out.level == OCW_NOTIFY_NONE);
    }
    {
        ocw_notify_pref_entry ents[2] = {
            { .channel_id = 7, .level = OCW_NOTIFY_MENTIONS, .follow_threads = 1 },
            { .channel_id = 9, .level = OCW_NOTIFY_NONE, .muted = 1, .muted_until_ms = 1700000123456ull },
        };
        ocw_notify_prefs in;
        in.notify_default = OCW_NOTIFY_MENTIONS;   /* REQ-134 */
        in.count = 2; in.entries = ents;
        ROUNDTRIP(ocw_encode_notify_prefs(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_NOTIFY_PREFS, h, p);
        ocw_notify_pref_entry got[4]; uint16_t n = 0; uint8_t dflt = 0xFF;
        CHECK(ocw_decode_notify_prefs(&p, got, 4, &n, &dflt) == OCW_OK && n == 2);
        CHECK(dflt == OCW_NOTIFY_MENTIONS);
        CHECK(got[0].channel_id == 7 && got[0].level == OCW_NOTIFY_MENTIONS && got[0].follow_threads == 1);
        CHECK(got[1].channel_id == 9 && got[1].level == OCW_NOTIFY_NONE && got[1].follow_threads == 0);
        CHECK(got[0].muted == 0 && got[0].muted_until_ms == 0);              /* REQ-137 */
        CHECK(got[1].muted == 1 && got[1].muted_until_ms == 1700000123456ull);
    }
    /* A mute for a set time (REQ-137): the minutes travel, and 0 is no end. */
    CHECK(OCW_PROTOCOL_VERSION >= 52);   /* timed mutes since 52 */
    {
        ocw_set_mute in = { 7, 1, 120 };
        ROUNDTRIP(ocw_encode_set_mute(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_MUTE, h, p);
        ocw_set_mute out = { 0, 0, 0 };
        CHECK(ocw_decode_set_mute(&p, &out) == OCW_OK && out.channel_id == 7 && out.muted == 1 && out.minutes == 120);
    }
    {
        ocw_set_mute in = { 9, 0, 0 };
        ROUNDTRIP(ocw_encode_set_mute(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_MUTE, h, p);
        ocw_set_mute out = { 1, 1, 1 };
        CHECK(ocw_decode_set_mute(&p, &out) == OCW_OK && out.channel_id == 9 && out.muted == 0 && out.minutes == 0);
    }
    /* Follow every thread in a conversation (REQ-282). */
    {
        ocw_set_channel_thread_follow in = { 7, 1 };
        ROUNDTRIP(ocw_encode_set_channel_thread_follow(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_SET_CHANNEL_THREAD_FOLLOW, h, p);
        ocw_set_channel_thread_follow out = { 0, 0 };
        CHECK(ocw_decode_set_channel_thread_follow(&p, &out) == OCW_OK && out.channel_id == 7 && out.on == 1);
    }
    {
        ocw_set_channel_thread_follow in = { 7, 1 };
        uint8_t fr[64];
        ocw_wbuf w; ocw_wbuf_init(&w, fr, sizeof fr);
        CHECK(ocw_encode_set_channel_thread_follow(&w, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
        fr[OCW_HEADER_SIZE + 8] = 2;                         /* not a flag */
        ocw_header h; ocw_rbuf p; ocw_set_channel_thread_follow out;
        CHECK(ocw_parse_frame(fr, w.len, &h, &p) == OCW_OK);
        CHECK(ocw_decode_set_channel_thread_follow(&p, &out) == OCW_E_MALFORMED);
    }
}

/* Drafts (REQ-223, ARCH-101). The empty body is the DELETE form and has to
 * survive the round trip as an empty string rather than a missing field, and a
 * body at the cap has to survive intact — a draft silently truncated on the
 * wire is worse than one refused. */
static void test_draft_frames(void) {
    CHECK(OCW_PROTOCOL_VERSION >= 88);   /* named drafts since 88 */
    {   /* a named draft (REQ-223): its id and its name cross */
        ocw_set_draft in = { 7, 0, ocw_slice_str(""), ocw_slice_str("later"), 42, ocw_slice_str("plan") };
        ROUNDTRIP(ocw_encode_set_draft(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_DRAFT, h, p);
        ocw_set_draft out;
        CHECK(ocw_decode_set_draft(&p, &out) == OCW_OK);
        CHECK(out.draft_id == 42 && out.name.len == 4 && !memcmp(out.name.ptr, "plan", 4));
    }
    {
        ocw_draft din = { 42, 7, 0, 5, ocw_slice_str(""), ocw_slice_str("later"), ocw_slice_str("plan") };
        ROUNDTRIP(ocw_encode_draft(&w, OCW_PROTOCOL_VERSION, &din), OCW_MSG_DRAFT, h, p);
        ocw_draft dout;
        CHECK(ocw_decode_draft(&p, &dout) == OCW_OK);
        CHECK(dout.id == 42 && dout.name.len == 4 && !memcmp(dout.name.ptr, "plan", 4));
    }
    {
        ocw_set_draft in = { 7, 0, ocw_slice_str(""), ocw_slice_str("half a thought"), 0, ocw_slice_str("") };
        ROUNDTRIP(ocw_encode_set_draft(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_DRAFT, h, p);
        ocw_set_draft out;
        CHECK(ocw_decode_set_draft(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.thread_root == 0);
        CHECK(out.body.len == 14 && memcmp(out.body.ptr, "half a thought", 14) == 0);
    }
    {   /* the delete form */
        ocw_set_draft in = { 7, 0, ocw_slice_str(""), ocw_slice_str(""), 0, ocw_slice_str("") };
        ROUNDTRIP(ocw_encode_set_draft(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_DRAFT, h, p);
        ocw_set_draft out;
        CHECK(ocw_decode_set_draft(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.body.len == 0);
    }
    {   /* thread_root carried, though no client writes one yet (ARCH-101) */
        ocw_set_draft in = { 7, 4242, ocw_slice_str(""), ocw_slice_str("x"), 0, ocw_slice_str("") };
        ROUNDTRIP(ocw_encode_set_draft(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_DRAFT, h, p);
        ocw_set_draft out;
        CHECK(ocw_decode_set_draft(&p, &out) == OCW_OK);
        CHECK(out.thread_root == 4242);
    }
    {
        ROUNDTRIP(ocw_encode_list_drafts(&w, OCW_PROTOCOL_VERSION), OCW_MSG_LIST_DRAFTS, h, p);
        (void)p;
    }
    {   /* a body at the cap, byte for byte */
        static char big[OCW_DRAFT_BODY_MAX];
        memset(big, 'x', sizeof big);
        ocw_slice bs = { (const uint8_t *)big, sizeof big };
        ocw_draft in = { 5, 9, 0, 1234567890123ULL, ocw_slice_str(""), bs, ocw_slice_str("") };
        ROUNDTRIP(ocw_encode_draft(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DRAFT, h, p);
        ocw_draft out;
        CHECK(ocw_decode_draft(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 9 && out.updated_ms == 1234567890123ULL);
        CHECK(out.body.len == OCW_DRAFT_BODY_MAX);
        CHECK(memcmp(out.body.ptr, big, OCW_DRAFT_BODY_MAX) == 0);
    }
    {   /* UNADDRESSED (REQ-229): no channel, a recipient list instead, and an
         * id that is the only thing telling two of them apart. */
        ocw_set_draft in = { 0, 0, ocw_slice_str("2,3"), ocw_slice_str("to nobody yet"), 0, ocw_slice_str("") };
        ROUNDTRIP(ocw_encode_set_draft(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_DRAFT, h, p);
        ocw_set_draft out;
        CHECK(ocw_decode_set_draft(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 0);
        CHECK(out.recipients.len == 3 && memcmp(out.recipients.ptr, "2,3", 3) == 0);
    }
    {
        ocw_drafts in = { 3 };
        ROUNDTRIP(ocw_encode_drafts(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DRAFTS, h, p);
        ocw_drafts out;
        CHECK(ocw_decode_drafts(&p, &out) == OCW_OK && out.count == 3);
    }
}

static void test_client_settings_frames(void) {
    {
        ocw_set_client_setting in = { ocw_slice_str("tui"), ocw_slice_str("mouse"), ocw_slice_str("1") };
        ROUNDTRIP(ocw_encode_set_client_setting(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_CLIENT_SETTING, h, p);
        ocw_set_client_setting out;
        CHECK(ocw_decode_set_client_setting(&p, &out) == OCW_OK);
        CHECK(out.client_type.len == 3 && memcmp(out.client_type.ptr, "tui", 3) == 0);
        CHECK(out.key.len == 5 && memcmp(out.key.ptr, "mouse", 5) == 0);
        CHECK(out.value.len == 1 && out.value.ptr[0] == '1');
    }
    {
        ocw_list_client_settings in = { ocw_slice_str("tui") };
        ROUNDTRIP(ocw_encode_list_client_settings(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_CLIENT_SETTINGS, h, p);
        ocw_list_client_settings out;
        CHECK(ocw_decode_list_client_settings(&p, &out) == OCW_OK);
        CHECK(out.client_type.len == 3 && memcmp(out.client_type.ptr, "tui", 3) == 0);
    }
    {
        ocw_client_setting_entry ents[2] = {
            { ocw_slice_str("mouse"), ocw_slice_str("1") },
            { ocw_slice_str("time_24h"), ocw_slice_str("0") },
        };
        ocw_client_settings in = { ocw_slice_str("tui"), 2, ents };
        ROUNDTRIP(ocw_encode_client_settings(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CLIENT_SETTINGS, h, p);
        ocw_client_setting_entry got[4]; ocw_client_settings out;
        CHECK(ocw_decode_client_settings(&p, &out, got, 4) == OCW_OK && out.count == 2);
        CHECK(out.client_type.len == 3 && memcmp(out.client_type.ptr, "tui", 3) == 0);
        CHECK(got[0].key.len == 5 && memcmp(got[0].key.ptr, "mouse", 5) == 0);
        CHECK(got[0].value.len == 1 && got[0].value.ptr[0] == '1');
        CHECK(got[1].key.len == 8 && memcmp(got[1].key.ptr, "time_24h", 8) == 0);
    }
}

static void test_read_cursor_frames(void) {
    ocw_read_cursor in = { 7, 42, 100 };
    ROUNDTRIP(ocw_encode_read_cursor(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_READ_CURSOR, h, p);
    ocw_read_cursor out;
    CHECK(ocw_decode_read_cursor(&p, &out) == OCW_OK);
    CHECK(out.channel_id == 7 && out.user_id == 42 && out.message_id == 100);
}

static void test_profile_frames(void) {
    {
        ocw_set_display_name in = { ocw_slice_str("Dana Q") };
        ROUNDTRIP(ocw_encode_set_display_name(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_DISPLAY_NAME, h, p);
        ocw_set_display_name out;
        CHECK(ocw_decode_set_display_name(&p, &out) == OCW_OK);
        CHECK(out.name.len == 6 && memcmp(out.name.ptr, "Dana Q", 6) == 0);
    }
    {
        ocw_profile_updated in = { 42, ocw_slice_str("Dana Q") };
        ROUNDTRIP(ocw_encode_profile_updated(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PROFILE_UPDATED, h, p);
        ocw_profile_updated out;
        CHECK(ocw_decode_profile_updated(&p, &out) == OCW_OK && out.user_id == 42);
        CHECK(out.display_name.len == 6 && memcmp(out.display_name.ptr, "Dana Q", 6) == 0);
    }
}

/* Private DMs (PRIVATE-DM.md): every frame round trips, and the sizes the daemon
 * relies on are enforced by the decoders. */
static void test_pdm_frames(void) {
    uint8_t hs[48], hdr[OCW_PDM_HEADER_LEN], ct[64];
    memset(hs, 1, sizeof hs); memset(hdr, 2, sizeof hdr); memset(ct, 3, sizeof ct);

    { ocw_pdm_open in = { 42, { hs, 32 } };
      ROUNDTRIP(ocw_encode_pdm_open(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PDM_OPEN, h, p);
      ocw_pdm_open out; CHECK(ocw_decode_pdm_open(&p, &out) == OCW_OK && out.peer == 42 && out.hs.len == 32); }
    { ocw_pdm_opened in = { 7, 42 };
      ROUNDTRIP(ocw_encode_pdm_opened(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PDM_OPENED, h, p);
      ocw_pdm_opened out; CHECK(ocw_decode_pdm_opened(&p, &out) == OCW_OK && out.pdm_id == 7 && out.peer == 42); }
    { ocw_pdm_invite in = { 7, 3, { hs, 32 } };
      ROUNDTRIP(ocw_encode_pdm_invite(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PDM_INVITE, h, p);
      ocw_pdm_invite out; CHECK(ocw_decode_pdm_invite(&p, &out) == OCW_OK && out.from == 3 && memcmp(out.hs.ptr, hs, 32) == 0); }
    { ocw_pdm_hs in = { 7, { hs, sizeof hs } };
      ROUNDTRIP(ocw_encode_pdm_hs(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_HS_FOR, &in), OCW_MSG_PDM_HS_FOR, h, p);
      ocw_pdm_hs out; CHECK(ocw_decode_pdm_hs(&p, &out) == OCW_OK && out.pdm_id == 7 && out.hs.len == sizeof hs); }
    { ocw_pdm_msg in = { 7, { hdr, sizeof hdr }, { ct, sizeof ct } };
      ROUNDTRIP(ocw_encode_pdm_msg(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_SEND, &in), OCW_MSG_PDM_SEND, h, p);
      ocw_pdm_msg out; CHECK(ocw_decode_pdm_msg(&p, &out) == OCW_OK && out.ct.len == sizeof ct && memcmp(out.header.ptr, hdr, sizeof hdr) == 0); }
    { ocw_pdm_end in = { 7, OCW_PDM_END_TAKEN };
      ROUNDTRIP(ocw_encode_pdm_end(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PDM_END, h, p);
      ocw_pdm_end out; CHECK(ocw_decode_pdm_end(&p, &out) == OCW_OK && out.reason == OCW_PDM_END_TAKEN); }

    /* Out of size: an empty or oversized handshake, a header of the wrong length,
     * a ciphertext shorter than its tag. */
    static uint8_t big[OCW_PDM_MAX_HS + 1];
    { ocw_pdm_hs in = { 7, { big, sizeof big } };
      ROUNDTRIP(ocw_encode_pdm_hs(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_HS, &in), OCW_MSG_PDM_HS, h, p);
      ocw_pdm_hs out; CHECK(ocw_decode_pdm_hs(&p, &out) == OCW_E_MALFORMED); }
    { ocw_pdm_open in = { 42, { hs, 0 } };
      ROUNDTRIP(ocw_encode_pdm_open(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PDM_OPEN, h, p);
      ocw_pdm_open out; CHECK(ocw_decode_pdm_open(&p, &out) == OCW_E_MALFORMED); }
    { ocw_pdm_msg in = { 7, { hdr, sizeof hdr - 1 }, { ct, sizeof ct } };
      ROUNDTRIP(ocw_encode_pdm_msg(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_MSG, &in), OCW_MSG_PDM_MSG, h, p);
      ocw_pdm_msg out; CHECK(ocw_decode_pdm_msg(&p, &out) == OCW_E_MALFORMED); }
    { ocw_pdm_msg in = { 7, { hdr, sizeof hdr }, { ct, 15 } };
      ROUNDTRIP(ocw_encode_pdm_msg(&w, OCW_PROTOCOL_VERSION, OCW_MSG_PDM_MSG, &in), OCW_MSG_PDM_MSG, h, p);
      ocw_pdm_msg out; CHECK(ocw_decode_pdm_msg(&p, &out) == OCW_E_MALFORMED); }
}

static void test_call_frames(void) {
    ocw_call_part pa[2];
    memset(pa, 0, sizeof pa);
    pa[0].user_id = 10; pa[0].slot = 0; memset(pa[0].device_key, 0xAA, OCW_CALL_DEVICE_KEY_LEN);
    pa[1].user_id = 20; pa[1].slot = 3; memset(pa[1].device_key, 0xBB, OCW_CALL_DEVICE_KEY_LEN);
    pa[0].codecs = OCW_CALL_CODEC_VP9; pa[1].codecs = 0x03;
    pa[1].flags = OCW_CALL_PART_AWAY;   /* the second's connection went: its seat is held */
    {
        /* A start: the conversation it is started from, the subject, the
         * starter's key and codecs, and who is asked. */
        uint64_t inv[3] = { 20, 30, 40 };
        ocw_call_start in = { 7, ocw_slice_str("Q3 pricing review"), {0}, OCW_CALL_CODEC_VP9, 3, inv, 555 };
        memset(in.device_key, 0x5C, OCW_CALL_DEVICE_KEY_LEN);
        ROUNDTRIP(ocw_encode_call_start(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_START, h, p);
        ocw_call_start out; uint64_t got[4];
        CHECK(ocw_decode_call_start(&p, &out, got, 4) == OCW_OK && out.from_channel == 7 && out.from_thread == 555);
        CHECK(out.subject.len == 17 && memcmp(out.subject.ptr, "Q3 pricing review", 17) == 0);
        CHECK(out.device_key[0] == 0x5C && out.device_key[31] == 0x5C);
        CHECK(out.n_invite == 3 && got[0] == 20 && got[2] == 40 && out.codecs == OCW_CALL_CODEC_VP9);
        /* A list longer than the caller's room is malformed, not cut short. */
        ocw_rbuf_init(&p, w.data + OCW_HEADER_SIZE, w.len - OCW_HEADER_SIZE);
        CHECK(ocw_decode_call_start(&p, &out, got, 2) == OCW_E_MALFORMED);
    }
    {
        ocw_call_join in = { 99, {0}, OCW_CALL_CODEC_VP9 };
        memset(in.device_key, 0x5D, OCW_CALL_DEVICE_KEY_LEN);
        ROUNDTRIP(ocw_encode_call_join(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_JOIN, h, p);
        ocw_call_join out;
        CHECK(ocw_decode_call_join(&p, &out) == OCW_OK && out.call_id == 99 && out.codecs == OCW_CALL_CODEC_VP9);
        CHECK(out.device_key[0] == 0x5D && out.device_key[31] == 0x5D);
    }
    {
        ocw_call_subject in = { 99, ocw_slice_str("Q4") };
        ROUNDTRIP(ocw_encode_call_subject(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_SUBJECT, h, p);
        ocw_call_subject out;
        CHECK(ocw_decode_call_subject(&p, &out) == OCW_OK && out.call_id == 99);
        CHECK(out.subject.len == 2 && memcmp(out.subject.ptr, "Q4", 2) == 0);
    }
    {
        ocw_call_leave in = { 99 };
        ROUNDTRIP(ocw_encode_call_leave(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_LEAVE, h, p);
        ocw_call_leave out; CHECK(ocw_decode_call_leave(&p, &out) == OCW_OK && out.call_id == 99);
    }
    {
        uint8_t tok[16]; for (int i = 0; i < 16; i++) tok[i] = (uint8_t)(i + 1);
        ocw_call_joined in = { 99, 41234, { tok, 16 }, 3, 5, 10, 1751200500000ull, 2, pa };
        ROUNDTRIP(ocw_encode_call_joined(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_JOINED, h, p);
        ocw_call_joined out; ocw_call_part got[8];
        CHECK(ocw_decode_call_joined(&p, &out, got, 8) == OCW_OK);
        CHECK(out.call_id == 99 && out.udp_port == 41234);
        CHECK(out.token.len == 16 && out.slot == 3 && out.epoch == 5 && out.starter == 10);
        CHECK(out.started_at == 1751200500000ull && out.count == 2);
        CHECK(got[0].user_id == 10 && got[1].user_id == 20 && got[1].slot == 3);
        CHECK(got[0].device_key[0] == 0xAA && got[1].device_key[31] == 0xBB);
        CHECK(got[0].codecs == OCW_CALL_CODEC_VP9 && got[1].codecs == 0x03);
        CHECK(got[0].flags == 0 && got[1].flags == OCW_CALL_PART_AWAY);
    }
    {
        ocw_call_roster in = { 99, 6, 2, pa };
        ROUNDTRIP(ocw_encode_call_roster(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_ROSTER, h, p);
        ocw_call_roster out; ocw_call_part got[8];
        CHECK(ocw_decode_call_roster(&p, &out, got, 8) == OCW_OK && out.count == 2 && out.epoch == 6);
        CHECK(out.call_id == 99 && got[1].user_id == 20 && got[1].device_key[0] == 0xBB);
        CHECK(got[1].codecs == 0x03 && got[0].flags == 0 && got[1].flags == OCW_CALL_PART_AWAY);
    }
    {
        uint64_t users[2] = { 30, 40 };
        ocw_call_invite in = { 99, 2, users };
        ROUNDTRIP(ocw_encode_call_invite(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_INVITE, h, p);
        ocw_call_invite out; uint64_t got[4];
        CHECK(ocw_decode_call_invite(&p, &out, got, 4) == OCW_OK && out.call_id == 99 && out.count == 2 && got[1] == 40);
    }
    {
        ocw_call_decline in = { 99 };
        ROUNDTRIP(ocw_encode_call_decline(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_DECLINE, h, p);
        ocw_call_decline out; CHECK(ocw_decode_call_decline(&p, &out) == OCW_OK && out.call_id == 99);
    }
    {
        ocw_call_end in = { 99 };
        ROUNDTRIP(ocw_encode_call_end(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_END, h, p);
        ocw_call_end out; CHECK(ocw_decode_call_end(&p, &out) == OCW_OK && out.call_id == 99);
    }
    {
        uint64_t parts[2] = { 10, 20 }, inv[1] = { 30 };
        ocw_call_state in = { 99, ocw_slice_str("standup"), 10, 1751200500000ull, 7, 8, OCW_CALL_STATE_RECORDING, 1, 2, parts, 1, inv, 20, 10,
                              2, { 10, 20, 0, 0 } };
        ROUNDTRIP(ocw_encode_call_state(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_STATE, h, p);
        ocw_call_state out; uint64_t gp[4], gi[4];
        CHECK(ocw_decode_call_state(&p, &out, gp, 4, gi, 4) == OCW_OK);
        CHECK(out.call_id == 99 && out.starter == 10 && out.ended == 1 && out.from_channel == 7 && out.chat_channel == 8);
        CHECK(out.flags == OCW_CALL_STATE_RECORDING);
        CHECK(out.subject.len == 7 && memcmp(out.subject.ptr, "standup", 7) == 0);
        CHECK(out.n_parts == 2 && gp[1] == 20 && out.n_invited == 1 && gi[0] == 30);
        CHECK(out.sharer == 20 && out.rec_by == 10);
        /* Everyone sharing (protocol 83), in the order they began. */
        CHECK(out.n_sharers == 2 && out.sharers[0] == 10 && out.sharers[1] == 20);
    }
    {
        ocw_call_share_sub in = { 99, 20 };
        ROUNDTRIP(ocw_encode_call_share_sub(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_SHARE_SUB, h, p);
        ocw_call_share_sub out; CHECK(ocw_decode_call_share_sub(&p, &out) == OCW_OK && out.call_id == 99 && out.sharer == 20);
    }
    {
        uint8_t s1[OCW_CALL_SEALED_LEN], s2[OCW_CALL_SEALED_LEN];
        memset(s1, 1, sizeof s1); memset(s2, 2, sizeof s2);
        ocw_call_key_entry e[2] = { { 20, { s1, sizeof s1 } }, { 30, { s2, sizeof s2 } } };
        ocw_call_key in = { 99, 6, 2, e };
        ROUNDTRIP(ocw_encode_call_key(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_KEY, h, p);
        ocw_call_key out; ocw_call_key_entry got[4];
        CHECK(ocw_decode_call_key(&p, &out, got, 4) == OCW_OK && out.count == 2 && out.epoch == 6);
        CHECK(got[1].recipient == 30 && got[1].sealed.len == OCW_CALL_SEALED_LEN && got[1].sealed.ptr[0] == 2);
    }
    {
        uint8_t s1[OCW_CALL_SEALED_LEN]; memset(s1, 9, sizeof s1);
        ocw_call_key_for in = { 99, 6, 10, { s1, sizeof s1 } };
        ROUNDTRIP(ocw_encode_call_key_for(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_KEY_FOR, h, p);
        ocw_call_key_for out;
        CHECK(ocw_decode_call_key_for(&p, &out) == OCW_OK && out.sender == 10 && out.epoch == 6);
        CHECK(out.call_id == 99 && out.sealed.len == OCW_CALL_SEALED_LEN && out.sealed.ptr[5] == 9);
    }
    {
        ocw_call_transcribe in = { 9, OCW_TRANSCRIBE_ALLOW };
        ROUNDTRIP(ocw_encode_call_transcribe(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_TRANSCRIBE, h, p);
        ocw_call_transcribe out;
        CHECK(ocw_decode_call_transcribe(&p, &out) == OCW_OK && out.call_id == 9 && out.action == OCW_TRANSCRIBE_ALLOW);
    }
    {
        uint64_t who[3] = { 4, 5, 6 }, got[3];
        ocw_call_transcription in = { 9, 1, 4, 3, who };
        ROUNDTRIP(ocw_encode_call_transcription(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_TRANSCRIPTION, h, p);
        ocw_call_transcription out;
        CHECK(ocw_decode_call_transcription(&p, &out, got, 3) == OCW_OK && out.call_id == 9 && out.on == 1 && out.by == 4 &&
              out.count == 3 && got[0] == 4 && got[2] == 6);
    }
    {
        /* More consenting than the reader holds is malformed. */
        uint64_t who[3] = { 4, 5, 6 }, got[2];
        ocw_call_transcription in = { 9, 1, 4, 3, who };
        ROUNDTRIP(ocw_encode_call_transcription(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_TRANSCRIPTION, h, p);
        ocw_call_transcription out;
        CHECK(ocw_decode_call_transcription(&p, &out, got, 2) != OCW_OK);
    }
    {
        ocw_create_search_channel in = { ocw_slice_str("releases"), ocw_slice_str("release OR ship"), OCW_SEARCH_SCOPE_PERSONAL };
        ROUNDTRIP(ocw_encode_create_search_channel(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CREATE_SEARCH_CHANNEL, h, p);
        ocw_create_search_channel out;
        CHECK(ocw_decode_create_search_channel(&p, &out) == OCW_OK && slice_eq_str(out.name, "releases") &&
              slice_eq_str(out.query, "release OR ship") && out.scope == OCW_SEARCH_SCOPE_PERSONAL);
    }
    {
        ocw_set_search_query in = { 41, ocw_slice_str("invoice") };
        ROUNDTRIP(ocw_encode_set_search_query(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_SEARCH_QUERY, h, p);
        ocw_set_search_query out;
        CHECK(ocw_decode_set_search_query(&p, &out) == OCW_OK && out.channel_id == 41 && slice_eq_str(out.query, "invoice"));
    }
    {
        ocw_search_channel_info in = { 41, ocw_slice_str("invoice"), OCW_SEARCH_SCOPE_PUBLIC, 6 };
        ROUNDTRIP(ocw_encode_search_channel_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEARCH_CHANNEL_INFO, h, p);
        ocw_search_channel_info out;
        CHECK(ocw_decode_search_channel_info(&p, &out) == OCW_OK && out.channel_id == 41 && slice_eq_str(out.query, "invoice") &&
              out.scope == OCW_SEARCH_SCOPE_PUBLIC && out.creator_id == 6);
    }
    {
        ocw_call_share in = { 7, 1 };
        ROUNDTRIP(ocw_encode_call_share(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_SHARE, h, p);
        ocw_call_share out;
        CHECK(ocw_decode_call_share(&p, &out) == OCW_OK && out.call_id == 7 && out.on == 1);
    }
    {
        /* CALL_MEDIA both ways: up carries no sender, down carries the relay's. */
        static const uint8_t ct[] = { 1, 2, 3, 4, 5, 6, 7 };
        ocw_call_media_pkt in = { 0, 0xBEEF, { ct, sizeof ct }, OCW_CALL_STREAM_CAMERA };
        ROUNDTRIP(ocw_encode_call_media_up(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_MEDIA, h, p);
        ocw_call_media_pkt out;
        CHECK(ocw_decode_call_media_up(&p, &out) == OCW_OK && out.sender == 0 && out.seq == 0xBEEF);
        CHECK(out.stream == OCW_CALL_STREAM_CAMERA);
        CHECK(out.ct.len == sizeof ct && memcmp(out.ct.ptr, ct, sizeof ct) == 0);
    }
    {
        ocw_call_media_pkt in = { 42, 7, { NULL, 0 }, OCW_CALL_STREAM_AUDIO };   /* a keepalive */
        ROUNDTRIP(ocw_encode_call_media_down(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_MEDIA, h, p);
        ocw_call_media_pkt out;
        CHECK(ocw_decode_call_media_down(&p, &out) == OCW_OK && out.sender == 42 && out.seq == 7 && out.ct.len == 0);
        CHECK(out.stream == OCW_CALL_STREAM_AUDIO);
    }
    {
        static const uint8_t ct[] = { 9, 8 };
        ocw_call_media_pkt in = { 42, 8, { ct, sizeof ct }, OCW_CALL_STREAM_SHARE };
        ROUNDTRIP(ocw_encode_call_media_down(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_MEDIA, h, p);
        ocw_call_media_pkt out;
        CHECK(ocw_decode_call_media_down(&p, &out) == OCW_OK && out.stream == OCW_CALL_STREAM_SHARE && out.ct.len == 2);
    }
    {
        ocw_call_camera in = { 7, 1 };
        ROUNDTRIP(ocw_encode_call_camera(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_CAMERA, h, p);
        ocw_call_camera out;
        CHECK(ocw_decode_call_camera(&p, &out) == OCW_OK && out.call_id == 7 && out.on == 1);
    }
    {
        /* Whose cameras: every one, or those named -- and more than the cap is
         * malformed rather than cut short. */
        static const uint64_t who[3] = { 11, 12, 13 };
        ocw_call_video_sub in = { 7, 0, 3, who };
        ROUNDTRIP(ocw_encode_call_video_sub(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_VIDEO_SUB, h, p);
        ocw_call_video_sub out; uint64_t users[OCW_MAX_CALL_PARTICIPANTS];
        ocw_rbuf keep = p;
        CHECK(ocw_decode_call_video_sub(&p, &out, users, OCW_MAX_CALL_PARTICIPANTS) == OCW_OK);
        CHECK(out.call_id == 7 && !out.all && out.count == 3 && out.users[0] == 11 && out.users[2] == 13);
        CHECK(ocw_decode_call_video_sub(&keep, &out, users, 2) == OCW_E_MALFORMED);
    }
    {
        ocw_call_video_sub all = { 7, 1, 0, NULL };
        ocw_call_video_sub out; uint64_t users[OCW_MAX_CALL_PARTICIPANTS];
        ROUNDTRIP(ocw_encode_call_video_sub(&w, OCW_PROTOCOL_VERSION, &all), OCW_MSG_CALL_VIDEO_SUB, h, p);
        CHECK(ocw_decode_call_video_sub(&p, &out, users, OCW_MAX_CALL_PARTICIPANTS) == OCW_OK && out.all && out.count == 0);
    }
    {
        /* Calls home's history (CALLS.md §1): the asking, and a page. */
        ocw_call_history in = { 1751200500000ull, 20 };
        ROUNDTRIP(ocw_encode_call_history(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_HISTORY, h, p);
        ocw_call_history out;
        CHECK(ocw_decode_call_history(&p, &out) == OCW_OK && out.before_ms == 1751200500000ull && out.limit == 20);
    }
    {
        ocw_call_hist_entry e[2] = {
            { 99, ocw_slice_str("standup"), 10, 1000, 0, OCW_CALL_RUNNING, 7, 8, 2, OCW_CALL_HIST_PENDING, 1, { 10 } },
            { 98, ocw_slice_str("Q3"), 11, 500, 900, OCW_CALL_ENDED_ALL, 0, 6, 3,
              OCW_CALL_HIST_JOINED | OCW_CALL_HIST_RECORDING | OCW_CALL_HIST_TRANSCRIPT, 3, { 11, 12, 13 } },
        };
        ocw_call_history_page pg = { 2, e, 1 };
        ROUNDTRIP(ocw_encode_call_history_page(&w, OCW_PROTOCOL_VERSION, &pg), OCW_MSG_CALL_HISTORY_PAGE, h, p);
        ocw_call_history_page got; ocw_call_hist_entry ge[4];
        ocw_rbuf keep = p;
        CHECK(ocw_decode_call_history_page(&p, &got, ge, 4) == OCW_OK && got.count == 2 && got.more == 1);
        CHECK(ge[0].call_id == 99 && slice_eq_str(ge[0].subject, "standup") && ge[0].flags == OCW_CALL_HIST_PENDING);
        CHECK(ge[1].ended_at == 900 && ge[1].end_reason == OCW_CALL_ENDED_ALL && ge[1].chat_channel == 6 && ge[1].n_people == 3);
        CHECK(ge[0].n_faces == 1 && ge[0].faces[0] == 10 && ge[1].n_faces == 3 && ge[1].faces[2] == 13);
        CHECK(ocw_decode_call_history_page(&keep, &got, ge, 1) == OCW_E_MALFORMED);   /* more than room */
    }
    {
        /* A call's page: its people, timeline, recordings and transcript. */
        ocw_call_detail in = { 99, 200 };
        ROUNDTRIP(ocw_encode_call_detail(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_DETAIL, h, p);
        ocw_call_detail dout;
        CHECK(ocw_decode_call_detail(&p, &dout) == OCW_OK && dout.call_id == 99 && dout.line_from == 200);
    }
    {
        ocw_call_stay st[1] = { { 10, 1000, 2000 } };
        ocw_call_invitee iv[2] = { { 10, 10, 1000, 0 }, { 20, 10, 1000, 1500 } };
        ocw_call_event ev[1] = { { 1200, 10, OCW_CALL_EV_SUBJECT, ocw_slice_str("Q4") } };
        ocw_call_recording rc[1] = { { 3, OCW_CALL_REC_READY, 10, 1100, 1900, 800, 123456, 77 } };
        ocw_call_tline ln[1] = { { 5, 20, 100, 900, ocw_slice_str("the margin") } };
        ocw_call_page pg = { 99, ocw_slice_str("Q4"), 10, 1000, 2000, OCW_CALL_ENDED_LEFT, 7, 8,
                            1, st, 2, iv, 1, ev, 1, rc, 1, ocw_slice_str("en"), 40, 0, 1, ln };
        ROUNDTRIP(ocw_encode_call_page(&w, OCW_PROTOCOL_VERSION, &pg), OCW_MSG_CALL_PAGE, h, p);
        static ocw_call_stay gs[OCW_CALL_PAGE_STAYS]; static ocw_call_invitee gi[OCW_CALL_PAGE_INVITEES];
        static ocw_call_event gev[OCW_CALL_PAGE_EVENTS]; static ocw_call_recording gr[OCW_CALL_PAGE_RECORDINGS];
        static ocw_call_tline gl[OCW_CALL_PAGE_LINES];
        ocw_call_page out;
        CHECK(ocw_decode_call_page(&p, &out, gs, gi, gev, gr, gl) == OCW_OK);
        CHECK(out.call_id == 99 && slice_eq_str(out.subject, "Q4") && out.end_reason == OCW_CALL_ENDED_LEFT);
        CHECK(out.n_stays == 1 && gs[0].left_at == 2000 && out.n_invitees == 2 && gi[1].declined_at == 1500);
        CHECK(out.n_events == 1 && gev[0].kind == OCW_CALL_EV_SUBJECT && slice_eq_str(gev[0].detail, "Q4"));
        CHECK(out.n_recordings == 1 && gr[0].state == OCW_CALL_REC_READY && gr[0].attachment_id == 77 && gr[0].bytes == 123456);
        CHECK(out.has_transcript && slice_eq_str(out.transcript_lang, "en") && out.n_lines_total == 40);
        CHECK(out.n_lines == 1 && gl[0].speaker == 20 && gl[0].end_ms == 900 && slice_eq_str(gl[0].text, "the margin"));
    }
    {
        ocw_call_delete in = { 99, OCW_CALL_DEL_RECORDING, 3 };
        ROUNDTRIP(ocw_encode_call_delete(&w, OCW_PROTOCOL_VERSION, OCW_MSG_CALL_DELETE, &in), OCW_MSG_CALL_DELETE, h, p);
        ocw_call_delete out;
        CHECK(ocw_decode_call_delete(&p, &out) == OCW_OK && out.call_id == 99 && out.what == OCW_CALL_DEL_RECORDING && out.id == 3);
    }
    {
        ocw_call_record rin = { 99, 1 };
        { ROUNDTRIP(ocw_encode_call_record(&w, OCW_PROTOCOL_VERSION, &rin), OCW_MSG_CALL_RECORD, h, p);
          ocw_call_record rout; CHECK(ocw_decode_call_record(&p, &rout) == OCW_OK && rout.call_id == 99 && rout.on == 1); }
        ocw_call_delete in = { 99, OCW_CALL_DEL_TRANSCRIPT, 0 };
        ROUNDTRIP(ocw_encode_call_delete(&w, OCW_PROTOCOL_VERSION, OCW_MSG_CALL_DELETED, &in), OCW_MSG_CALL_DELETED, h, p);
        ocw_call_delete out;
        CHECK(ocw_decode_call_delete(&p, &out) == OCW_OK && out.what == OCW_CALL_DEL_TRANSCRIPT);
    }
}

/* User groups (REQ-307-309): every frame round-trips, and a list longer than
 * its cap is malformed rather than truncated. */
static void test_group_frames(void) {
    {
        ROUNDTRIP(ocw_encode_list_groups(&w, OCW_PROTOCOL_VERSION), OCW_MSG_LIST_GROUPS, h, p);
        CHECK(ocw_decode_list_groups(&p) == OCW_OK);
    }
    {
        ocw_create_group in = { ocw_slice_str("design"), ocw_slice_str("Design"), ocw_slice_str("the pixel people") };
        ROUNDTRIP(ocw_encode_create_group(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CREATE_GROUP, h, p);
        ocw_create_group out;
        CHECK(ocw_decode_create_group(&p, &out) == OCW_OK);
        CHECK(slice_eq_str(out.handle, "design") && slice_eq_str(out.name, "Design") &&
              slice_eq_str(out.description, "the pixel people"));
    }
    {
        ocw_update_group in = { 7, ocw_slice_str("ux"), ocw_slice_str("UX"), ocw_slice_str("") };
        ROUNDTRIP(ocw_encode_update_group(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_UPDATE_GROUP, h, p);
        ocw_update_group out;
        CHECK(ocw_decode_update_group(&p, &out) == OCW_OK);
        CHECK(out.group_id == 7 && slice_eq_str(out.handle, "ux") && out.description.len == 0);
    }
    {
        ocw_group_ref in = { 7 };
        ROUNDTRIP(ocw_encode_delete_group(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DELETE_GROUP, h, p);
        ocw_group_ref out;
        CHECK(ocw_decode_group_ref(&p, &out) == OCW_OK && out.group_id == 7);
    }
    {
        ocw_group_ref in = { 8 };
        ROUNDTRIP(ocw_encode_group_deleted(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_GROUP_DELETED, h, p);
        ocw_group_ref out;
        CHECK(ocw_decode_group_ref(&p, &out) == OCW_OK && out.group_id == 8);
    }
    {
        static ocw_group_members_op in, out;
        in.group_id = 7; in.count = 3; in.user_ids[0] = 1; in.user_ids[1] = 2; in.user_ids[2] = 99;
        ROUNDTRIP(ocw_encode_group_members_op(&w, OCW_PROTOCOL_VERSION, OCW_MSG_GROUP_REMOVE_MEMBERS, &in),
                  OCW_MSG_GROUP_REMOVE_MEMBERS, h, p);
        CHECK(ocw_decode_group_members_op(&p, &out) == OCW_OK);
        CHECK(out.group_id == 7 && out.count == 3 && out.user_ids[2] == 99);
    }
    {
        uint64_t mem[3] = { 4, 5, 6 };
        ocw_group_info in = { 7, ocw_slice_str("design"), ocw_slice_str("Design"), ocw_slice_str("d"), 1, 3, mem };
        ROUNDTRIP(ocw_encode_group_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_GROUP_INFO, h, p);
        uint64_t got[4]; ocw_group_info out;
        CHECK(ocw_decode_group_info(&p, &out, got, 4) == OCW_OK);
        CHECK(out.group_id == 7 && out.created_by == 1 && out.count == 3 && out.members[1] == 5 &&
              slice_eq_str(out.handle, "design"));
        /* More members than the reader holds: refused, not cut short. */
        ocw_rbuf p2; ocw_header h2;
        CHECK(ocw_parse_frame(frame, w.len, &h2, &p2) == OCW_OK);
        CHECK(ocw_decode_group_info(&p2, &out, got, 2) == OCW_E_MALFORMED);
    }
    {
        ocw_groups_end in = { 12 };
        ROUNDTRIP(ocw_encode_groups_end(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_GROUPS_END, h, p);
        ocw_groups_end out;
        CHECK(ocw_decode_groups_end(&p, &out) == OCW_OK && out.count == 12);
    }
    {
        ocw_channel_group_op in = { 3, 7 };
        ROUNDTRIP(ocw_encode_channel_group_op(&w, OCW_PROTOCOL_VERSION, OCW_MSG_CHANNEL_ADD_GROUP, &in),
                  OCW_MSG_CHANNEL_ADD_GROUP, h, p);
        ocw_channel_group_op out;
        CHECK(ocw_decode_channel_group_op(&p, &out) == OCW_OK && out.channel_id == 3 && out.group_id == 7);
    }
    {
        uint64_t ids[2] = { 7, 9 };
        ocw_channel_groups in = { 3, 2, ids };
        ROUNDTRIP(ocw_encode_channel_groups(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CHANNEL_GROUPS, h, p);
        uint64_t got[OCW_MAX_CHANNEL_GROUPS]; ocw_channel_groups out;
        CHECK(ocw_decode_channel_groups(&p, &out, got, OCW_MAX_CHANNEL_GROUPS) == OCW_OK);
        CHECK(out.channel_id == 3 && out.count == 2 && out.group_ids[1] == 9);
    }
    {
        uint64_t ids[2] = { 4, 6 };
        ocw_channel_via_group in = { 3, 2, ids };
        ROUNDTRIP(ocw_encode_channel_via_group(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CHANNEL_VIA_GROUP, h, p);
        uint64_t got[4]; ocw_channel_via_group out;
        CHECK(ocw_decode_channel_via_group(&p, &out, got, 4) == OCW_OK);
        CHECK(out.channel_id == 3 && out.count == 2 && out.user_ids[1] == 6);
        ocw_rbuf p2; ocw_header h2;
        CHECK(ocw_parse_frame(frame, w.len, &h2, &p2) == OCW_OK);
        CHECK(ocw_decode_channel_via_group(&p2, &out, got, 1) == OCW_E_MALFORMED);
    }
    {
        ocw_mention_unresolved_more in = { 3, 99, 10 };
        ROUNDTRIP(ocw_encode_mention_unresolved_more(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MENTION_UNRESOLVED_MORE, h, p);
        ocw_mention_unresolved_more out;
        CHECK(ocw_decode_mention_unresolved_more(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 3 && out.message_id == 99 && out.total == 10);
    }
    {   /* A delete taken back (REQ-052): the request, and the message whole again. */
        ocw_restore in = { 7, 42 };
        ROUNDTRIP(ocw_encode_restore(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_RESTORE, h, p);
        ocw_restore out;
        CHECK(ocw_decode_restore(&p, &out) == OCW_OK && out.channel_id == 7 && out.message_id == 42);
    }
    {
        ocw_broadcast in = { 42, 7, 3, 1000, 0, ocw_slice_str("back again"), 0, {{0}}, {0}, 0, 0, 0, {0}, {0} };
        ROUNDTRIP(ocw_encode_msg_restored(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MSG_RESTORED, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK && out.message_id == 42 && out.channel_id == 7 &&
              out.body.len == 10 && !memcmp(out.body.ptr, "back again", 10));
    }
    {   /* Critical failures (REQ-263): the summary, the entries, an acknowledgement. */
        ocw_alerts_summary in = { 3, 1 };
        ROUNDTRIP(ocw_encode_alerts_summary(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_ALERTS_SUMMARY, h, p);
        ocw_alerts_summary out;
        CHECK(ocw_decode_alerts_summary(&p, &out) == OCW_OK && out.unacked == 3 && out.current == 1);
    }
    {
        ROUNDTRIP(ocw_encode_alerts_list(&w, OCW_PROTOCOL_VERSION), OCW_MSG_ALERTS_LIST, h, p);
        CHECK(p.len == p.pos);
    }
    {
        ocw_alert_ack ain = { 42 };
        ROUNDTRIP(ocw_encode_alert_ack(&w, OCW_PROTOCOL_VERSION, &ain), OCW_MSG_ALERT_ACK, h, p);
        ocw_alert_ack aout;
        CHECK(ocw_decode_alert_ack(&p, &aout) == OCW_OK && aout.alert_id == 42);
    }
    {
        ocw_alert two[2] = {
            { 7, 1000, 5000, 4, 1, 0, ocw_slice_str("tls.obtain"), ocw_slice_str("the CA refused the order") },
            { 6, 900, 900, 1, 0, 1, ocw_slice_str("tls.expiring"), ocw_slice_str("") } };
        ocw_alerts lin = { 2, two };
        ROUNDTRIP(ocw_encode_alerts(&w, OCW_PROTOCOL_VERSION, &lin), OCW_MSG_ALERTS, h, p);
        ocw_alert got[2]; ocw_alerts lout;
        CHECK(ocw_decode_alerts(&p, &lout, got, 2) == OCW_OK && lout.count == 2);
        CHECK(got[0].id == 7 && got[0].first_ms == 1000 && got[0].last_ms == 5000 && got[0].count == 4 &&
              got[0].current == 1 && got[0].acked == 0 && got[0].key.len == 10 &&
              !memcmp(got[0].message.ptr, "the CA refused the order", 24));
        CHECK(got[1].id == 6 && got[1].acked == 1 && got[1].message.len == 0);
        ocw_rbuf p2; ocw_header h2;
        CHECK(ocw_parse_frame(frame, w.len, &h2, &p2) == OCW_OK);
        CHECK(ocw_decode_alerts(&p2, &lout, got, 1) == OCW_E_MALFORMED);           /* more than room for */
        char big[OCW_MAX_ALERT_MESSAGE + 1]; memset(big, 'x', sizeof big);
        two[0].message = (ocw_slice){ (const uint8_t *)big, sizeof big };
        CHECK(ocw_encode_alerts(&w, OCW_PROTOCOL_VERSION, &lin) == OCW_E_MALFORMED);  /* over the cap */
    }
    {   /* The encoders refuse a type that is not theirs. */
        uint8_t buf[64]; ocw_wbuf w2; ocw_wbuf_init(&w2, buf, sizeof buf);
        ocw_channel_group_op op = { 1, 2 };
        CHECK(ocw_encode_channel_group_op(&w2, OCW_PROTOCOL_VERSION, OCW_MSG_SEND, &op) == OCW_E_MALFORMED);
    }
}

static void test_webhook_frames(void) {
    {
        ocw_create_webhook in = { 9, ocw_slice_str("github") };
        ROUNDTRIP(ocw_encode_create_webhook(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CREATE_WEBHOOK, h, p);
        ocw_create_webhook out;
        CHECK(ocw_decode_create_webhook(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 9 && slice_eq_str(out.label, "github"));
    }
    {
        uint8_t tok[OCW_SESSION_TOKEN_LEN];
        for (int i = 0; i < (int)OCW_SESSION_TOKEN_LEN; i++) tok[i] = (uint8_t)(i * 7 + 1);
        ocw_webhook_info in = { 5, 9, { tok, sizeof tok } };
        ROUNDTRIP(ocw_encode_webhook_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_WEBHOOK_INFO, h, p);
        ocw_webhook_info out;
        CHECK(ocw_decode_webhook_info(&p, &out) == OCW_OK);
        CHECK(out.webhook_id == 5 && out.channel_id == 9 && out.token.len == OCW_SESSION_TOKEN_LEN);
        CHECK(memcmp(out.token.ptr, tok, sizeof tok) == 0);
    }
    {
        ocw_list_webhooks in = { 9 };
        ROUNDTRIP(ocw_encode_list_webhooks(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_WEBHOOKS, h, p);
        ocw_list_webhooks out;
        CHECK(ocw_decode_list_webhooks(&p, &out) == OCW_OK && out.channel_id == 9);
    }
    {
        ocw_webhook_list_entry ents[2] = { { 1, 9, ocw_slice_str("ci"), 0 },
                                          { 2, 9, ocw_slice_str("bot"), 1 } };
        ocw_webhook_list in = { 2, ents };
        ROUNDTRIP(ocw_encode_webhook_list(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_WEBHOOK_LIST, h, p);
        ocw_webhook_list_entry got[4]; uint16_t n = 0;
        CHECK(ocw_decode_webhook_list(&p, got, 4, &n) == OCW_OK && n == 2);
        CHECK(got[0].webhook_id == 1 && slice_eq_str(got[0].label, "ci") && got[0].disabled == 0);
        CHECK(got[1].webhook_id == 2 && got[1].disabled == 1);
    }
    {
        ocw_delete_webhook in = { 5 };
        ROUNDTRIP(ocw_encode_delete_webhook(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DELETE_WEBHOOK, h, p);
        ocw_delete_webhook out;
        CHECK(ocw_decode_delete_webhook(&p, &out) == OCW_OK && out.webhook_id == 5);
    }
    {
        ocw_webhook_deleted in = { 5 };
        ROUNDTRIP(ocw_encode_webhook_deleted(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_WEBHOOK_DELETED, h, p);
        ocw_webhook_deleted out;
        CHECK(ocw_decode_webhook_deleted(&p, &out) == OCW_OK && out.webhook_id == 5);
    }
}

static void test_attachment_frames(void) {
    uint8_t idem[OCW_IDEM_SIZE];
    for (int i = 0; i < (int)OCW_IDEM_SIZE; i++) idem[i] = (uint8_t)(0x30 + i);
    uint8_t digest[32];
    for (int i = 0; i < 32; i++) digest[i] = (uint8_t)(0xC0 + i);
    {
        ocw_upload_begin in; in.channel_id = 5; memcpy(in.idem, idem, OCW_IDEM_SIZE);
        in.filename = ocw_slice_str("report.pdf"); in.mime = ocw_slice_str("application/pdf");
        in.total_size = 1048576;
        in.media_kind = OCW_MEDIA_SNIPPET;   /* as of 44: a snippet says so */
        in.alt = ocw_slice_str("");          /* as of 60: an image's description */
        ROUNDTRIP(ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_UPLOAD_BEGIN, h, p);
        ocw_upload_begin out;
        CHECK(ocw_decode_upload_begin(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 5 && memcmp(out.idem, idem, OCW_IDEM_SIZE) == 0);
        CHECK(slice_eq_str(out.filename, "report.pdf") && slice_eq_str(out.mime, "application/pdf"));
        CHECK(out.total_size == 1048576 && out.media_kind == OCW_MEDIA_SNIPPET);
    }
    {   /* An image's description: at upload, changed, told (60). */
        ocw_upload_begin in; memset(&in, 0, sizeof in);
        in.channel_id = 5; in.filename = ocw_slice_str("cat.png"); in.mime = ocw_slice_str("image/png");
        in.total_size = 10; in.alt = ocw_slice_str("A cat asleep on a keyboard");
        ROUNDTRIP(ocw_encode_upload_begin(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_UPLOAD_BEGIN, h, p);
        ocw_upload_begin out;
        CHECK(ocw_decode_upload_begin(&p, &out) == OCW_OK && slice_eq_str(out.alt, "A cat asleep on a keyboard"));
    }
    {
        ocw_set_alt_text sa = { 41, ocw_slice_str("A cat") }, sb;
        ROUNDTRIP(ocw_encode_set_alt_text(&w, OCW_PROTOCOL_VERSION, &sa), OCW_MSG_SET_ALT_TEXT, h, p);
        CHECK(ocw_decode_set_alt_text(&p, &sb) == OCW_OK && sb.attachment_id == 41 && slice_eq_str(sb.alt, "A cat"));
    }
    {
        ocw_alt_text ta = { 7, 8, 41, ocw_slice_str("A cat") }, tb;
        ROUNDTRIP(ocw_encode_alt_text(&w, OCW_PROTOCOL_VERSION, &ta), OCW_MSG_ALT_TEXT, h, p);
        CHECK(ocw_decode_alt_text(&p, &tb) == OCW_OK && tb.channel_id == 7 && tb.message_id == 8 && tb.attachment_id == 41 &&
              slice_eq_str(tb.alt, "A cat"));
    }
    {   /* A channel's bookmarks (64). */
        ocw_list_bookmarks la = { 7 }, lb;
        ROUNDTRIP(ocw_encode_list_bookmarks(&w, OCW_PROTOCOL_VERSION, &la), OCW_MSG_LIST_BOOKMARKS, h, p);
        CHECK(ocw_decode_list_bookmarks(&p, &lb) == OCW_OK && lb.channel_id == 7);
    }
    {
        static ocw_bookmarks ba, bb;
        memset(&ba, 0, sizeof ba);
        ba.channel_id = 7; ba.n = 2;
        ba.items[0].id = 1; ba.items[0].title = ocw_slice_str("Design doc"); ba.items[0].address = ocw_slice_str("https://example.com/design");
        ba.items[1].id = 2; ba.items[1].title = ocw_slice_str("The plan"); ba.items[1].address = ocw_slice_str("openchime://ws/c/7/m/42"); ba.items[1].as_tab = 1;
        ROUNDTRIP(ocw_encode_bookmarks(&w, OCW_PROTOCOL_VERSION, &ba), OCW_MSG_BOOKMARKS, h, p);
        CHECK(ocw_decode_bookmarks(&p, &bb) == OCW_OK && bb.channel_id == 7 && bb.n == 2 && bb.items[1].id == 2 &&
              slice_eq_str(bb.items[0].title, "Design doc") && slice_eq_str(bb.items[1].address, "openchime://ws/c/7/m/42") &&
              !bb.items[0].as_tab && bb.items[1].as_tab == 1);
        /* Cut short: refused, not read past its end. */
        ocw_wbuf w2; uint8_t b2[512]; ocw_wbuf_init(&w2, b2, sizeof b2);
        CHECK(ocw_encode_bookmarks(&w2, OCW_PROTOCOL_VERSION, &ba) == OCW_OK);
        ocw_rbuf r2; ocw_rbuf_init(&r2, b2 + OCW_HEADER_SIZE, w2.len - OCW_HEADER_SIZE - 5);
        CHECK(ocw_decode_bookmarks(&r2, &bb) != OCW_OK);
    }
    {
        ocw_set_bookmark sa = { 7, 0, ocw_slice_str("Dashboard"), ocw_slice_str("https://example.com/d"), 1 }, sb;
        ROUNDTRIP(ocw_encode_set_bookmark(&w, OCW_PROTOCOL_VERSION, &sa), OCW_MSG_SET_BOOKMARK, h, p);
        CHECK(ocw_decode_set_bookmark(&p, &sb) == OCW_OK && sb.channel_id == 7 && sb.bookmark_id == 0 &&
              slice_eq_str(sb.title, "Dashboard") && slice_eq_str(sb.address, "https://example.com/d") && sb.as_tab == 1);
    }
    {
        ocw_remove_bookmark ra = { 7, 3 }, rb;
        ROUNDTRIP(ocw_encode_remove_bookmark(&w, OCW_PROTOCOL_VERSION, &ra), OCW_MSG_REMOVE_BOOKMARK, h, p);
        CHECK(ocw_decode_remove_bookmark(&p, &rb) == OCW_OK && rb.channel_id == 7 && rb.bookmark_id == 3);
    }
    {
        ocw_move_bookmark ma = { 7, 3, 0 }, mb;
        ROUNDTRIP(ocw_encode_move_bookmark(&w, OCW_PROTOCOL_VERSION, &ma), OCW_MSG_MOVE_BOOKMARK, h, p);
        CHECK(ocw_decode_move_bookmark(&p, &mb) == OCW_OK && mb.bookmark_id == 3 && mb.position == 0);
    }
    {   /* A DM turned into a private channel (74). */
        ocw_propose_dm_conversion a = { 9, ocw_slice_str("design-crew") }, b;
        ROUNDTRIP(ocw_encode_propose_dm_conversion(&w, OCW_PROTOCOL_VERSION, &a), OCW_MSG_PROPOSE_DM_CONVERSION, h, p);
        CHECK(ocw_decode_propose_dm_conversion(&p, &b) == OCW_OK && b.channel_id == 9 && slice_eq_str(b.name, "design-crew"));
    }
    {
        ocw_answer_dm_conversion a = { 9, 1 }, b;
        ROUNDTRIP(ocw_encode_answer_dm_conversion(&w, OCW_PROTOCOL_VERSION, &a), OCW_MSG_ANSWER_DM_CONVERSION, h, p);
        CHECK(ocw_decode_answer_dm_conversion(&p, &b) == OCW_OK && b.channel_id == 9 && b.agree == 1);
    }
    {
        uint64_t cid = 0;
        ROUNDTRIP(ocw_encode_withdraw_dm_conversion(&w, OCW_PROTOCOL_VERSION, 9), OCW_MSG_WITHDRAW_DM_CONVERSION, h, p);
        CHECK(ocw_decode_withdraw_dm_conversion(&p, &cid) == OCW_OK && cid == 9);
    }
    {
        static ocw_dm_conversion a, b;
        memset(&a, 0, sizeof a);
        a.channel_id = 9; a.proposed_by = 2; a.name = ocw_slice_str("design-crew"); a.count = 2; a.agreed[0] = 2; a.agreed[1] = 4;
        ROUNDTRIP(ocw_encode_dm_conversion(&w, OCW_PROTOCOL_VERSION, &a), OCW_MSG_DM_CONVERSION, h, p);
        CHECK(ocw_decode_dm_conversion(&p, &b) == OCW_OK && b.channel_id == 9 && b.proposed_by == 2 && b.count == 2 &&
              b.agreed[1] == 4 && slice_eq_str(b.name, "design-crew"));
    }
    {
        ocw_upload_ready in = { 99, OCW_ATTACH_CHUNK_SIZE, 262144 };
        ROUNDTRIP(ocw_encode_upload_ready(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_UPLOAD_READY, h, p);
        ocw_upload_ready out;
        CHECK(ocw_decode_upload_ready(&p, &out) == OCW_OK);
        CHECK(out.attachment_id == 99 && out.chunk_size == OCW_ATTACH_CHUNK_SIZE && out.window_bytes == 262144);
    }
    {
        ocw_upload_chunk in; in.attachment_id = 99; in.seq = 3;
        in.data = (ocw_slice){ (const uint8_t *)"blobbytes", 9 };
        ROUNDTRIP(ocw_encode_upload_chunk(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_UPLOAD_CHUNK, h, p);
        ocw_upload_chunk out;
        CHECK(ocw_decode_upload_chunk(&p, &out) == OCW_OK);
        CHECK(out.attachment_id == 99 && out.seq == 3 && out.data.len == 9);
        CHECK(memcmp(out.data.ptr, "blobbytes", 9) == 0);
    }
    {
        ocw_upload_ack in = { 99, 4 };
        ROUNDTRIP(ocw_encode_upload_ack(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_UPLOAD_ACK, h, p);
        ocw_upload_ack out;
        CHECK(ocw_decode_upload_ack(&p, &out) == OCW_OK && out.attachment_id == 99 && out.acked_through == 4);
    }
    {
        ocw_upload_end in = { 99 };
        ROUNDTRIP(ocw_encode_upload_end(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_UPLOAD_END, h, p);
        ocw_upload_end out;
        CHECK(ocw_decode_upload_end(&p, &out) == OCW_OK && out.attachment_id == 99);
    }
    {
        ocw_upload_ok in; in.attachment_id = 99; in.size = 1048576;
        in.sha256 = (ocw_slice){ digest, 32 };
        ROUNDTRIP(ocw_encode_upload_ok(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_UPLOAD_OK, h, p);
        ocw_upload_ok out;
        CHECK(ocw_decode_upload_ok(&p, &out) == OCW_OK);
        CHECK(out.attachment_id == 99 && out.size == 1048576 && out.sha256.len == 32);
        CHECK(memcmp(out.sha256.ptr, digest, 32) == 0);
    }
    {
        ocw_download_begin in = { 99 };
        ROUNDTRIP(ocw_encode_download_begin(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DOWNLOAD_BEGIN, h, p);
        ocw_download_begin out;
        CHECK(ocw_decode_download_begin(&p, &out) == OCW_OK && out.attachment_id == 99);
    }
    {
        ocw_download_info in; in.attachment_id = 99;
        in.filename = ocw_slice_str("report.pdf"); in.mime = ocw_slice_str("application/pdf");
        in.total_size = 1048576; in.sha256 = (ocw_slice){ digest, 32 };
        ROUNDTRIP(ocw_encode_download_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DOWNLOAD_INFO, h, p);
        ocw_download_info out;
        CHECK(ocw_decode_download_info(&p, &out) == OCW_OK);
        CHECK(out.attachment_id == 99 && out.total_size == 1048576);
        CHECK(slice_eq_str(out.filename, "report.pdf") && out.sha256.len == 32);
    }
    {
        ocw_download_chunk in; in.attachment_id = 99; in.seq = 0;
        in.data = (ocw_slice){ (const uint8_t *)"xyz", 3 };
        ROUNDTRIP(ocw_encode_download_chunk(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DOWNLOAD_CHUNK, h, p);
        ocw_download_chunk out;
        CHECK(ocw_decode_download_chunk(&p, &out) == OCW_OK);
        CHECK(out.attachment_id == 99 && out.seq == 0 && out.data.len == 3);
    }
    {
        ocw_download_end in = { 99 };
        ROUNDTRIP(ocw_encode_download_end(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DOWNLOAD_END, h, p);
        ocw_download_end out;
        CHECK(ocw_decode_download_end(&p, &out) == OCW_OK && out.attachment_id == 99);
    }
    {
        ocw_transfer_cancel in = { 99 };
        ROUNDTRIP(ocw_encode_transfer_cancel(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_TRANSFER_CANCEL, h, p);
        ocw_transfer_cancel out;
        CHECK(ocw_decode_transfer_cancel(&p, &out) == OCW_OK && out.attachment_id == 99);
    }
    /* SEND with a trailing attachment-id list (REQ-140 linking). */
    {
        ocw_send in = {0}; in.channel_id = 3; memset(in.idem, 0x11, OCW_IDEM_SIZE);
        in.body = ocw_slice_str("see file");
        in.n_attach = 2; in.attach_ids[0] = 100; in.attach_ids[1] = 200;
        ROUNDTRIP(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEND, h, p);
        ocw_send out = {0};
        CHECK(ocw_decode_send(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 3 && out.n_attach == 2);
        CHECK(out.attach_ids[0] == 100 && out.attach_ids[1] == 200);
        CHECK(slice_eq_str(out.body, "see file"));
    }
    /* Zero attachments -> the list is omitted; decode yields n_attach 0. */
    {
        ocw_send in = {0}; in.channel_id = 3; in.body = ocw_slice_str("plain");
        ROUNDTRIP(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SEND, h, p);
        ocw_send out = {0};
        CHECK(ocw_decode_send(&p, &out) == OCW_OK && out.n_attach == 0);
        CHECK(slice_eq_str(out.body, "plain"));
    }
    /* BROADCAST carrying attachment metadata AND a display-name override. */
    {
        ocw_broadcast in = { 5, 3, 42, 999, 0, ocw_slice_str("here"), 0, {{0}}, {0}, 0, 0, 0, {0}, {0} };
        in.n_attach = 1;
        in.attach[0].id = 77; in.attach[0].filename = ocw_slice_str("a.png");
        in.attach[0].mime = ocw_slice_str("image/png"); in.attach[0].size = 4096;
        in.attach[0].alt = ocw_slice_str("A green build badge");   /* 60: an image's description */
        in.author_name = ocw_slice_str("GitHub CI");
        ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK);
        CHECK(out.n_attach == 1 && out.attach[0].id == 77 && out.attach[0].size == 4096);
        CHECK(slice_eq_str(out.attach[0].filename, "a.png"));
        CHECK(slice_eq_str(out.attach[0].alt, "A green build badge"));
        CHECK(slice_eq_str(out.author_name, "GitHub CI"));
    }
    /* Author name with NO attachments: a zero attachment count precedes the name
     * (REQ-170 display-name override, ARCH-71). */
    {
        ocw_broadcast in = { 6, 3, 42, 999, 0, ocw_slice_str("hi"), 0, {{0}}, {0}, 0, 0, 0, {0}, {0} };
        in.author_name = ocw_slice_str("Zapier");
        ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK);
        CHECK(out.n_attach == 0 && slice_eq_str(out.author_name, "Zapier"));
        CHECK(slice_eq_str(out.body, "hi"));
    }
    /* No attachments and no name -> byte-identical to the original layout. */
    {
        ocw_broadcast in = { 7, 3, 42, 999, 0, ocw_slice_str("plain"), 0, {{0}}, {0}, 0, 0, 0, {0}, {0} };
        ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK);
        CHECK(out.n_attach == 0 && out.author_name.len == 0 && slice_eq_str(out.body, "plain"));
    }
}

/* The files list and its paging cursor (REQ-143): the request carries where the
 * caller left off, the terminator says whether more remain. */
static void test_file_frames(void) {
    {   /* Someone your invitation brought in has joined (protocol 93). */
        ocw_invitee_joined in = { 1234 };
        ROUNDTRIP(ocw_encode_invitee_joined(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_INVITEE_JOINED, h, p);
        ocw_invitee_joined out;
        CHECK(ocw_decode_invitee_joined(&p, &out) == OCW_OK && out.user_id == 1234);
    }
    CHECK(OCW_PROTOCOL_VERSION >= 85);   /* LIST_FILES' uploader_id since 85 */
    {   /* A channel's feeds (REQ-403). */
        ocw_list_channel_feeds in = { 7 };
        ROUNDTRIP(ocw_encode_list_channel_feeds(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_CHANNEL_FEEDS, h, p);
        ocw_list_channel_feeds out;
        CHECK(ocw_decode_list_channel_feeds(&p, &out) == OCW_OK && out.channel_id == 7);
    }
    {
        ocw_set_channel_feed in = { OCW_FEED_ADD, 7, 0, ocw_slice_str("https://news.example.test/rss.xml") };
        ROUNDTRIP(ocw_encode_set_channel_feed(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_CHANNEL_FEED, h, p);
        ocw_set_channel_feed out;
        CHECK(ocw_decode_set_channel_feed(&p, &out) == OCW_OK && out.op == OCW_FEED_ADD && out.channel_id == 7 &&
              slice_eq_str(out.url, "https://news.example.test/rss.xml"));
    }
    {
        ocw_channel_feed_entry e[2] = {
            { 3, ocw_slice_str("https://a.example.test/feed"), ocw_slice_str("A news"), 11, 0, 1751200500000ull },
            { 4, ocw_slice_str("https://b.example.test/atom"), ocw_slice_str(""), 12, 1, 0 },
        };
        ocw_channel_feeds in = { 7, 2, e };
        ROUNDTRIP(ocw_encode_channel_feeds(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CHANNEL_FEEDS, h, p);
        ocw_channel_feed_entry out[4]; uint16_t n = 0; uint64_t ch = 0;
        CHECK(ocw_decode_channel_feeds(&p, &ch, out, 4, &n) == OCW_OK && ch == 7 && n == 2 &&
              out[0].feed_id == 3 && slice_eq_str(out[0].title, "A news") && out[0].last_ok_ms == 1751200500000ull &&
              out[1].paused == 1 && out[1].added_by == 12 && out[1].title.len == 0);
    }
    {   /* The sidebar's suggestions: asked for, and answered. */
        ROUNDTRIP(ocw_encode_get_sidebar_suggestions(&w, OCW_PROTOCOL_VERSION), OCW_MSG_GET_SIDEBAR_SUGGESTIONS, h, p);
    }
    {
        static ocw_sidebar_suggestions in = { 2, { { OCW_SUGGEST_OFTEN, 2, { 5, 9 } }, { OCW_SUGGEST_QUIET, 3, { 6, 7, 1ull << 40 } } } }, out;
        ROUNDTRIP(ocw_encode_sidebar_suggestions(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SIDEBAR_SUGGESTIONS, h, p);
        CHECK(ocw_decode_sidebar_suggestions(&p, &out) == OCW_OK && out.n == 2 && out.items[0].kind == OCW_SUGGEST_OFTEN &&
              out.items[0].n == 2 && out.items[0].ids[1] == 9 && out.items[1].kind == OCW_SUGGEST_QUIET && out.items[1].n == 3 &&
              out.items[1].ids[2] == 1ull << 40);
        in.items[1].n = OCW_MAX_SUGGEST_CHANNELS + 1;
        uint8_t big[1024]; ocw_wbuf bw; ocw_wbuf_init(&bw, big, sizeof big);
        CHECK(ocw_encode_sidebar_suggestions(&bw, OCW_PROTOCOL_VERSION, &in) == OCW_E_TOO_LARGE);
    }
    {   /* A caption: a transcribed call's line, live. */
        ocw_call_caption in = { 9, 42, 61000, ocw_slice_str("we ship on friday") }, out;
        ROUNDTRIP(ocw_encode_call_caption(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CALL_CAPTION, h, p);
        CHECK(ocw_decode_call_caption(&p, &out) == OCW_OK && out.call_id == 9 && out.speaker == 42 && out.at_ms == 61000 &&
              slice_eq_str(out.text, "we ship on friday"));
    }
    {   /* Who can see a file (REQ-143). */
        ocw_file_access in = { 41 };
        ROUNDTRIP(ocw_encode_file_access(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FILE_ACCESS, h, p);
        ocw_file_access out;
        CHECK(ocw_decode_file_access(&p, &out) == OCW_OK && out.attachment_id == 41);
    }
    {
        ocw_file_access_info in = { 41, 7, OCW_CHANNEL_KIND, ocw_slice_str("design"), 12 };
        ROUNDTRIP(ocw_encode_file_access_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FILE_ACCESS_INFO, h, p);
        ocw_file_access_info out;
        CHECK(ocw_decode_file_access_info(&p, &out) == OCW_OK && out.attachment_id == 41 && out.channel_id == 7 &&
              out.kind == OCW_CHANNEL_KIND && slice_eq_str(out.name, "design") && out.members == 12);
    }
    {
        ocw_list_files in = { 7, 1751200500000ull, 42, ocw_slice_str("Report"), 9, 11 };
        ROUNDTRIP(ocw_encode_list_files(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_FILES, h, p);
        ocw_list_files out;
        CHECK(ocw_decode_list_files(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.before_ms == 1751200500000ull && out.before_id == 42 && out.folder_id == 9 &&
              out.uploader_id == 11);
        CHECK(slice_eq_str(out.name, "Report"));   /* 66: a search by name */
    }
    {   /* A person's own folders (REQ-143). */
        ROUNDTRIP(ocw_encode_list_file_folders(&w, OCW_PROTOCOL_VERSION), OCW_MSG_LIST_FILE_FOLDERS, h, p);
    }
    {
        ocw_set_file_folder in = { OCW_FOLDER_MOVE, 5, ocw_slice_str("Contracts"), 3 };
        ROUNDTRIP(ocw_encode_set_file_folder(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_FILE_FOLDER, h, p);
        ocw_set_file_folder out;
        CHECK(ocw_decode_set_file_folder(&p, &out) == OCW_OK && out.op == OCW_FOLDER_MOVE && out.folder_id == 5 &&
              slice_eq_str(out.name, "Contracts") && out.position == 3);
    }
    {
        ocw_file_folder_item in = { OCW_FOLDER_ITEM_ADD, 5, 77 };
        ROUNDTRIP(ocw_encode_file_folder_item(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FILE_FOLDER_ITEM, h, p);
        ocw_file_folder_item out;
        CHECK(ocw_decode_file_folder_item(&p, &out) == OCW_OK && out.op == OCW_FOLDER_ITEM_ADD && out.folder_id == 5 &&
              out.attachment_id == 77);
    }
    {
        ocw_file_folder_entry e[2] = { { 5, ocw_slice_str("Starred"), 0, 12, OCW_FOLDER_KIND_STARRED }, { 8, ocw_slice_str("Design"), 1, 0, OCW_FOLDER_KIND_OWN } };
        const uint64_t star[2] = { 77, 1u << 31 };
        ocw_file_folders in = { 2, e, 2, star };
        ROUNDTRIP(ocw_encode_file_folders(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FILE_FOLDERS, h, p);
        ocw_file_folder_entry out[4]; uint16_t n = 0;
        uint64_t got[4]; uint16_t ns = 0;
        CHECK(ocw_decode_file_folders_starred(&p, out, 4, &n, got, 4, &ns) == OCW_OK && n == 2 && out[0].folder_id == 5 && out[0].count == 12 &&
              out[0].kind == OCW_FOLDER_KIND_STARRED && slice_eq_str(out[1].name, "Design") && out[1].position == 1 && out[1].kind == OCW_FOLDER_KIND_OWN &&
              ns == 2 && got[0] == 77 && got[1] == 1u << 31);
    }
    {   /* More than the cap is refused on both sides. */
        static ocw_file_folder_entry e[OCW_MAX_FOLDER_ROWS + 1];
        for (unsigned i = 0; i <= OCW_MAX_FOLDER_ROWS; i++) { e[i].folder_id = i + 1; e[i].name = ocw_slice_str("f"); }
        ocw_file_folders in = { (uint16_t)(OCW_MAX_FOLDER_ROWS + 1), e, 0, NULL };
        uint8_t big[4096]; ocw_wbuf bw; ocw_wbuf_init(&bw, big, sizeof big);
        CHECK(ocw_encode_file_folders(&bw, OCW_PROTOCOL_VERSION, &in) == OCW_E_TOO_LARGE);
        static const uint64_t many[OCW_MAX_FOLDER_FILES + 1] = { 1 };
        ocw_file_folders stars = { 1, e, (uint16_t)(OCW_MAX_FOLDER_FILES + 1), many };
        CHECK(ocw_encode_file_folders(&bw, OCW_PROTOCOL_VERSION, &stars) == OCW_E_TOO_LARGE);
    }
    {   /* The first page asks with no cursor. */
        ocw_list_files in = { 0, 0, 0, {0}, 0, 0 };
        ROUNDTRIP(ocw_encode_list_files(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_FILES, h, p);
        ocw_list_files out;
        CHECK(ocw_decode_list_files(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 0 && out.before_ms == 0 && out.before_id == 0 && out.name.len == 0 && out.folder_id == 0 &&
              out.uploader_id == 0);
    }
    {
        ocw_file_entry in = { 11, 7, 22, 33, 4096, 1751200500000ull, 1,
                             ocw_slice_str("notes.pdf"), ocw_slice_str("application/pdf"), 0, 0 };
        ROUNDTRIP(ocw_encode_file_entry(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FILE_ENTRY, h, p);
        ocw_file_entry out;
        CHECK(ocw_decode_file_entry(&p, &out) == OCW_OK);
        CHECK(out.attachment_id == 11 && out.channel_id == 7 && out.message_id == 22);
        CHECK(out.uploader_id == 33 && out.size == 4096 && out.reclaimed == 1);
        CHECK(out.filename.len == 9 && memcmp(out.filename.ptr, "notes.pdf", 9) == 0);
    }
    {
        ocw_files in = { 7, 200, 1 };
        ROUNDTRIP(ocw_encode_files(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FILES, h, p);
        ocw_files out;
        CHECK(ocw_decode_files(&p, &out) == OCW_OK);
        CHECK(out.channel_id == 7 && out.count == 200 && out.more == 1);
    }
    {   /* The last page says so. */
        ocw_files in = { 7, 3, 0 };
        ROUNDTRIP(ocw_encode_files(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_FILES, h, p);
        ocw_files out;
        CHECK(ocw_decode_files(&p, &out) == OCW_OK && out.more == 0 && out.count == 3);
    }
}

static void test_backfill_and_error(void) {
    {
        ocw_cursor cursors[3] = { {7, 1000}, {8, 0}, {9, 512} };
        ocw_backfill_request in = { 3, cursors };
        ROUNDTRIP(ocw_encode_backfill_request(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_BACKFILL_REQUEST, h, p);
        ocw_cursor out[3]; uint16_t n = 0;
        CHECK(ocw_decode_backfill_request(&p, out, 3, &n) == OCW_OK);
        CHECK(n == 3);
        CHECK(out[0].channel_id == 7 && out[0].after_message_id == 1000);
        CHECK(out[2].channel_id == 9 && out[2].after_message_id == 512);
    }
    {   /* count == 0 (a fresh client bootstrapping) */
        ocw_backfill_request in = { 0, NULL };
        ROUNDTRIP(ocw_encode_backfill_request(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_BACKFILL_REQUEST, h, p);
        ocw_cursor out[1]; uint16_t n = 99;
        CHECK(ocw_decode_backfill_request(&p, out, 1, &n) == OCW_OK);
        CHECK(n == 0);
    }
    {   /* cap smaller than wire count: still well-formed, count reported */
        ocw_cursor cursors[3] = { {1, 1}, {2, 2}, {3, 3} };
        ocw_backfill_request in = { 3, cursors };
        ROUNDTRIP(ocw_encode_backfill_request(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_BACKFILL_REQUEST, h, p);
        ocw_cursor out[2]; uint16_t n = 0;
        CHECK(ocw_decode_backfill_request(&p, out, 2, &n) == OCW_OK);
        CHECK(n == 3);                       /* wire count exceeds our capacity */
        CHECK(out[0].channel_id == 1 && out[1].channel_id == 2);
    }
    {
        ocw_backfill_done in = { 4242, 1 };
        ROUNDTRIP(ocw_encode_backfill_done(&w, OCW_PROTOCOL_VERSION, &in),
                  OCW_MSG_BACKFILL_DONE, h, p);
        ocw_backfill_done out;
        CHECK(ocw_decode_backfill_done(&p, &out) == OCW_OK);
        CHECK(out.more == 1);
        CHECK(out.high_water == 4242);
    }
    {
        uint8_t idem[OCW_IDEM_SIZE]; memset(idem, 0x5A, sizeof idem);
        ocw_error in;
        in.code = OCW_ERR_SEND_RATE_LIMITED; in.fatal = 0;
        in.context.ptr = idem; in.context.len = OCW_IDEM_SIZE;
        in.message = ocw_slice_str("slow down");
        ROUNDTRIP(ocw_encode_error(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_ERROR, h, p);
        ocw_error out;
        CHECK(ocw_decode_error(&p, &out) == OCW_OK);
        CHECK(out.code == OCW_ERR_SEND_RATE_LIMITED && out.fatal == 0);
        CHECK(out.context.len == OCW_IDEM_SIZE && out.context.ptr[0] == 0x5A);
        CHECK(slice_eq_str(out.message, "slow down"));
    }
}

/* --- Size limits (§2.1) ------------------------------------------------- */
static void test_size_limits(void) {
    memset(big, 'x', sizeof big);

    /* A body at exactly MAX_BODY_SIZE fits within a frame (headroom reconciles
     * REQ-054's 64KB body with the 65KB frame cap). */
    ocw_send in = {0}; in.channel_id = 1; memset(in.idem, 0, OCW_IDEM_SIZE);
    in.body.ptr = big; in.body.len = OCW_MAX_BODY_SIZE;
    ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
    CHECK(ocw_encode_send(&w, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
    CHECK(w.len <= OCW_MAX_FRAME_SIZE);

    /* One byte over the body cap is rejected before any writing. */
    in.body.len = OCW_MAX_BODY_SIZE + 1;
    ocw_wbuf w2; ocw_wbuf_init(&w2, frame, sizeof frame);
    CHECK(ocw_encode_send(&w2, OCW_PROTOCOL_VERSION, &in) == OCW_E_BODY_TOO_LARGE);

    /* A writer with too small a buffer reports overflow, not a scribble. */
    uint8_t tiny[4];
    ocw_wbuf w3; ocw_wbuf_init(&w3, tiny, sizeof tiny);
    ocw_welcome wel = { 1, 0 };
    CHECK(ocw_encode_welcome(&w3, &wel) == OCW_E_OVERFLOW);
}

/* --- Malformed frames --------------------------------------------------- */
static void test_malformed(void) {
    ocw_header h; ocw_rbuf p;

    /* Fewer than 8 bytes: no header. */
    uint8_t tiny[4] = {0};
    CHECK(ocw_parse_frame(tiny, sizeof tiny, &h, &p) == OCW_E_MALFORMED);

    /* length below the 4-byte minimum. */
    uint8_t bad_len[8] = {0,0,0,3, 0,1, 0,2};
    CHECK(ocw_parse_frame(bad_len, sizeof bad_len, &h, &p) == OCW_E_MALFORMED);

    /* length claiming a frame past MAX_FRAME_SIZE. */
    uint32_t huge = OCW_MAX_FRAME_SIZE; /* 4 + huge > MAX_FRAME_SIZE */
    uint8_t big_len[8];
    big_len[0] = (uint8_t)(huge >> 24); big_len[1] = (uint8_t)(huge >> 16);
    big_len[2] = (uint8_t)(huge >> 8);  big_len[3] = (uint8_t)huge;
    big_len[4] = 0; big_len[5] = 1; big_len[6] = 0; big_len[7] = 2;
    CHECK(ocw_parse_frame(big_len, sizeof big_len, &h, &p) == OCW_E_TOO_LARGE);

    /* Header says length N but the buffer is short (incomplete frame). */
    uint8_t incomplete[8] = {0,0,0,100, 0,1, 0,0x22};
    CHECK(ocw_parse_frame(incomplete, sizeof incomplete, &h, &p) == OCW_E_MALFORMED);

    /* A str length prefix that overruns the payload -> decode underflow. */
    uint8_t overrun[6] = {0,1, 0,1, 0,255}; /* min_ver, max_ver, str len=255, no bytes */
    ocw_rbuf pr; ocw_rbuf_init(&pr, overrun, sizeof overrun);
    ocw_hello hello;
    CHECK(ocw_decode_hello(&pr, &hello) == OCW_E_MALFORMED);

    /* Trailing bytes after a complete payload -> not this v1 layout. */
    uint8_t trailing[11] = {0,2, 0,0,0,0,0,0,0,0, 0xFF}; /* welcome payload + 1 extra */
    ocw_rbuf tr; ocw_rbuf_init(&tr, trailing, sizeof trailing);
    ocw_welcome wel;
    CHECK(ocw_decode_welcome(&tr, &wel) == OCW_E_MALFORMED);
}

/* --- Version negotiation (§3.2) ----------------------------------------- */
static void test_version_negotiation(void) {
    uint16_t chosen = 0, code = 0;

    /* Overlapping ranges pick min(server_max, client_max). */
    CHECK(ocw_negotiate_version(1, 3, 1, 2, &chosen, &code) == OCW_OK);
    CHECK(chosen == 2);
    CHECK(ocw_negotiate_version(1, 2, 1, 5, &chosen, &code) == OCW_OK);
    CHECK(chosen == 2);
    CHECK(ocw_negotiate_version(2, 2, 1, 2, &chosen, &code) == OCW_OK);
    CHECK(chosen == 2);

    /* Client too old: its max is below the server's minimum. */
    CHECK(ocw_negotiate_version(1, 1, 2, 3, &chosen, &code) == OCW_E_MALFORMED);
    CHECK(code == OCW_ERR_VERSION_TOO_OLD);

    /* Client too new: its min is above the server's maximum. */
    CHECK(ocw_negotiate_version(4, 5, 1, 3, &chosen, &code) == OCW_E_MALFORMED);
    CHECK(code == OCW_ERR_VERSION_TOO_NEW);
}


/* Storage status (REQ-214): a fixed-width report, so the round-trip is the
 * whole contract. */
static void test_storage_status_frames(void) {
    uint8_t buf[256];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_storage_status in = { 1000, 200, 50, 7, 3, 2, 1, 12345, 30, 256, 1, 1 };
    CHECK(ocw_encode_storage_status(&w, OCW_PROTOCOL_VERSION, &in) == OCW_OK);

    ocw_header h; ocw_rbuf r;
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK);
    CHECK(h.msg_type == OCW_MSG_STORAGE_STATUS);
    ocw_storage_status out;
    CHECK(ocw_decode_storage_status(&r, &out) == OCW_OK);
    CHECK(out.total_bytes == 1000 && out.avail_bytes == 200);
    CHECK(out.attach_bytes == 50 && out.attach_count == 7);
    CHECK(out.reclaimed_orphan == 3 && out.reclaimed_expired == 2 && out.reclaimed_evicted == 1);
    CHECK(out.last_reclaim_ms == 12345);
    CHECK(out.max_age_days == 30 && out.reserve_bytes == 256);
    CHECK(out.evict_enabled == 1 && out.under_pressure == 1);

    /* The request carries no body. */
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_storage_status_req(&w, OCW_PROTOCOL_VERSION) == OCW_OK);
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK);
    CHECK(h.msg_type == OCW_MSG_STORAGE_STATUS_REQ);
}

/* USAGE_REQ and USAGE (REQ-043): the period asked, and the figures round-trip,
 * a private channel's empty name included; a frame claiming more rows than the
 * caps is refused rather than written past the caller's arrays. */
static void test_usage_frames(void) {
    static uint8_t buf[4096];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_usage_req rq = { 30 };
    CHECK(ocw_encode_usage_req(&w, OCW_PROTOCOL_VERSION, &rq) == OCW_OK);
    ocw_header h; ocw_rbuf r;
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK && h.msg_type == OCW_MSG_USAGE_REQ);
    ocw_usage_req rq2 = { 0 };
    CHECK(ocw_decode_usage_req(&r, &rq2) == OCW_OK && rq2.days == 30);

    ocw_usage_day days[3] = { { 20403, 4, 17 }, { 20404, 0, 0 }, { 20405, 6, 41 } };
    ocw_usage_week weeks[2] = { { 202645, 7 }, { 202646, 6 } };
    ocw_usage_channel ch[2] = { { 11, 30, 0, ocw_slice_str("general") }, { 12, 9, 1, ocw_slice_str("") } };
    ocw_usage in = { 3, 3, days, 2, weeks, 2, ch, 4096, 165, { 0, 2, 1, 0, 3 } };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_usage(&w, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK && h.msg_type == OCW_MSG_USAGE);
    ocw_usage_day od[OCW_USAGE_MAX_DAYS]; ocw_usage_week ow[OCW_USAGE_MAX_WEEKS];
    ocw_usage_channel oc[OCW_USAGE_TOP_CHANNELS];
    ocw_usage out;
    CHECK(ocw_decode_usage(&r, &out, od, ow, oc) == OCW_OK);
    CHECK(out.days == 3 && out.n_days == 3 && out.n_weeks == 2 && out.n_channels == 2);
    CHECK(out.day[0].day == 20403 && out.day[0].active == 4 && out.day[0].messages == 17);
    CHECK(out.day[2].active == 6 && out.day[2].messages == 41);
    CHECK(out.week[0].week == 202645 && out.week[1].active == 6);
    CHECK(out.channel[0].channel_id == 11 && out.channel[0].messages == 30 && !out.channel[0].is_private &&
          slice_eq_str(out.channel[0].name, "general"));
    CHECK(out.channel[1].is_private && out.channel[1].name.len == 0);
    CHECK(out.heavy_budget_mb == 4096 && out.heavy_held_mb == 165 && out.heavy_waiting[0] == 0 &&
          out.heavy_waiting[1] == 2 && out.heavy_waiting[2] == 1 && out.heavy_waiting[4] == 3);

    /* More rows than the caps: refused at both ends. */
    static ocw_usage_day many[OCW_USAGE_MAX_DAYS + 1];
    ocw_usage big = { 91, OCW_USAGE_MAX_DAYS + 1, many, 0, NULL, 0, NULL, 0, 0, { 0 } };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_usage(&w, OCW_PROTOCOL_VERSION, &big) != OCW_OK);
    /* An empty USAGE is 26 bytes of payload (days, three counts, then the heavy
     * work's 18); one whose day count is forged to 65535 is refused before a row
     * is read. */
    ocw_usage none = { 1, 0, NULL, 0, NULL, 0, NULL, 0, 0, { 0 } };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_usage(&w, OCW_PROTOCOL_VERSION, &none) == OCW_OK);
    buf[w.len - 24] = 0xFF; buf[w.len - 23] = 0xFF;
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK);
    CHECK(ocw_decode_usage(&r, &out, od, ow, oc) == OCW_E_MALFORMED);
}

/* HEAVY_QUEUED: a render or an export waiting for memory, round trip. */
static void test_heavy_queued(void) {
    uint8_t buf[64];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_heavy_queued in = { OCW_HEAVY_KIND_EXPORT, 0x1122334455667788ull }, out = { 0, 0 };
    CHECK(ocw_encode_heavy_queued(&w, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
    ocw_header h; ocw_rbuf r;
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK && h.msg_type == OCW_MSG_HEAVY_QUEUED);
    CHECK(ocw_decode_heavy_queued(&r, &out) == OCW_OK && out.kind == OCW_HEAVY_KIND_EXPORT && out.id == 0x1122334455667788ull);
}

/* MAIL_ADDRESS, MAIL_ADDRESS_INFO and OPEN_EMAIL_CONVERSATION there and back; an
 * operation that is none, and a list too long, refused. */
static void test_mail_frames(void) {
    static uint8_t b[OCW_MAIL_ALLOW_MAX + 200];
    static char list[OCW_MAIL_ALLOW_MAX + 2];
    ocw_wbuf w; ocw_header h; ocw_rbuf r;
    ocw_mail_address a = { OCW_MAIL_ON, 7, OCW_MAIL_LIST, ocw_slice_str("@x.example") }, a2;
    ocw_wbuf_init(&w, b, sizeof b);
    CHECK(ocw_encode_mail_address(&w, OCW_PROTOCOL_VERSION, &a) == OCW_OK && ocw_parse_frame(b, w.len, &h, &r) == OCW_OK && h.msg_type == OCW_MSG_MAIL_ADDRESS);
    CHECK(ocw_decode_mail_address(&r, &a2) == OCW_OK && a2.op == a.op && a2.channel_id == 7 && a2.policy == a.policy && a2.allow.len == 10);
    memset(list, 'a', OCW_MAIL_ALLOW_MAX + 1);
    for (int k = 0; k < 2; k++) {
        a = (ocw_mail_address){ k ? 9 : OCW_MAIL_ON, 7, 0, ocw_slice_str(k ? "" : list) };
        ocw_wbuf_init(&w, b, sizeof b);
        CHECK(ocw_encode_mail_address(&w, OCW_PROTOCOL_VERSION, &a) == OCW_OK && ocw_parse_frame(b, w.len, &h, &r) == OCW_OK && ocw_decode_mail_address(&r, &a2) != OCW_OK);
    }
    ocw_mail_address_info i = { 7, 1, 1, 2, ocw_slice_str("a+b@x.example"), ocw_slice_str("c") }, i2;
    ocw_wbuf_init(&w, b, sizeof b);
    CHECK(ocw_encode_mail_address_info(&w, OCW_PROTOCOL_VERSION, &i) == OCW_OK && ocw_parse_frame(b, w.len, &h, &r) == OCW_OK && h.msg_type == OCW_MSG_MAIL_ADDRESS_INFO);
    CHECK(ocw_decode_mail_address_info(&r, &i2) == OCW_OK && i2.channel_id == 7 && i2.sources && i2.on && i2.policy == 2 && i2.address.len == 13 && i2.allow.len == 1);
    ocw_slice s;
    ocw_wbuf_init(&w, b, sizeof b);
    CHECK(ocw_encode_open_email_conversation(&w, OCW_PROTOCOL_VERSION, ocw_slice_str("a@b.example")) == OCW_OK && ocw_parse_frame(b, w.len, &h, &r) == OCW_OK);
    CHECK(h.msg_type == OCW_MSG_OPEN_EMAIL_CONVERSATION && ocw_decode_open_email_conversation(&r, &s) == OCW_OK && s.len == 11);
}

/* SET_EMAIL_PREFS and EMAIL_PREFS: the same fields both ways, and one cut short refused. */
static void test_email_prefs(void) {
    ocw_email_prefs in = { 7, 1, 240, 1, 0x3E, 1439, 1 }, out;
    uint8_t b[64];
    for (int k = 0; k < 2; k++) {
        ocw_wbuf w; ocw_header h; ocw_rbuf r;
        memset(&out, 0, sizeof out);
        ocw_wbuf_init(&w, b, sizeof b);
        CHECK((k ? ocw_encode_email_prefs(&w, OCW_PROTOCOL_VERSION, &in) : ocw_encode_set_email_prefs(&w, OCW_PROTOCOL_VERSION, &in)) == OCW_OK);
        CHECK(ocw_parse_frame(b, w.len, &h, &r) == OCW_OK && h.msg_type == (k ? OCW_MSG_EMAIL_PREFS : OCW_MSG_SET_EMAIL_PREFS));
        ocw_rbuf cut = r;
        CHECK(ocw_decode_email_prefs(&r, &out) == OCW_OK && in.levels == out.levels && in.mentions == out.mentions && in.delay_min == out.delay_min && in.digest == out.digest &&
              in.digest_days == out.digest_days && in.digest_min == out.digest_min && in.new_signin == out.new_signin);
        cut.len--;
        CHECK(ocw_decode_email_prefs(&cut, &out) != OCW_OK);
    }
}

/* RECAP_SET and RECAP: a daily recap round trips both ways, a negative offset
 * included; too many channels, a time past the day or a day bit past Saturday
 * refused. */
static void test_recap_frames(void) {
    uint8_t buf[512];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_recap in; memset(&in, 0, sizeof in);
    in.time_min = 450; in.days = 0x3E; in.tz_offset_min = -300; in.count = 2; in.channels[0] = 11; in.channels[1] = 0x1122334455ull;
    ocw_header h; ocw_rbuf r; ocw_recap out;
    CHECK(ocw_encode_recap(&w, OCW_PROTOCOL_VERSION, OCW_MSG_RECAP_SET, &in) == OCW_OK);
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK && h.msg_type == OCW_MSG_RECAP_SET);
    CHECK(ocw_decode_recap(&r, &out) == OCW_OK && out.time_min == 450 && out.days == 0x3E && out.tz_offset_min == -300 &&
          out.count == 2 && out.channels[0] == 11 && out.channels[1] == 0x1122334455ull);
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_recap(&w, OCW_PROTOCOL_VERSION, OCW_MSG_RECAP, &in) == OCW_OK);
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK && h.msg_type == OCW_MSG_RECAP);
    ocw_recap bad = in;
    bad.count = OCW_RECAP_MAX + 1;
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_recap(&w, OCW_PROTOCOL_VERSION, OCW_MSG_RECAP, &bad) != OCW_OK);
    bad = in; bad.time_min = 1440;
    CHECK(ocw_encode_recap(&w, OCW_PROTOCOL_VERSION, OCW_MSG_RECAP, &bad) != OCW_OK);
    bad = in; bad.days = 0x80;
    CHECK(ocw_encode_recap(&w, OCW_PROTOCOL_VERSION, OCW_MSG_RECAP, &bad) != OCW_OK);
}

/* SET_USER_MUTE and MUTED_USERS: one person muted or not, and the whole list
 * back, an empty one included; a list longer than the cap is refused. */
static void test_user_mute_frames(void) {
    static uint8_t buf[4096];
    ocw_wbuf w; ocw_wbuf_init(&w, buf, sizeof buf);
    ocw_set_user_mute sm = { 42, 1 };
    CHECK(ocw_encode_set_user_mute(&w, OCW_PROTOCOL_VERSION, &sm) == OCW_OK);
    ocw_header h; ocw_rbuf r;
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK && h.msg_type == OCW_MSG_SET_USER_MUTE);
    ocw_set_user_mute out = { 0, 0 };
    CHECK(ocw_decode_set_user_mute(&r, &out) == OCW_OK && out.muted_id == 42 && out.on == 1);

    uint64_t ids[3] = { 7, 9, 11 }, got[OCW_MAX_MUTED_USERS];
    uint16_t n = 0;
    ocw_muted_users mu = { 3, ids };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_muted_users(&w, OCW_PROTOCOL_VERSION, &mu) == OCW_OK);
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK && h.msg_type == OCW_MSG_MUTED_USERS);
    CHECK(ocw_decode_muted_users(&r, got, &n) == OCW_OK && n == 3 && got[0] == 7 && got[2] == 11);

    ocw_muted_users none = { 0, NULL };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_muted_users(&w, OCW_PROTOCOL_VERSION, &none) == OCW_OK);
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK);
    CHECK(ocw_decode_muted_users(&r, got, &n) == OCW_OK && n == 0);
    /* The empty list is a 2-byte count; forged to 65535 it is refused before a
     * row is read. */
    buf[w.len - 2] = 0xFF; buf[w.len - 1] = 0xFF;
    CHECK(ocw_parse_frame(buf, w.len, &h, &r) == OCW_OK);
    CHECK(ocw_decode_muted_users(&r, got, &n) == OCW_E_MALFORMED);
    ocw_muted_users big = { OCW_MAX_MUTED_USERS + 1, ids };
    ocw_wbuf_init(&w, buf, sizeof buf);
    CHECK(ocw_encode_muted_users(&w, OCW_PROTOCOL_VERSION, &big) != OCW_OK);
}

/* Every reason code is distinct.
 *
 * This exists because they were not. INVALID_MESSAGE (REQ-224) was added in
 * 2026-08 reusing 3014, which REGISTER_DEVICE_TOKEN's INVALID_DEVICE_TOKEN had
 * held since 2026-07 -- so one number meant two things and a client reading the
 * ERROR frame could not tell which. Nothing caught it because nothing looked.
 *
 * Listed explicitly rather than derived: an enum cannot be enumerated in C, and
 * a test that walks a range would pass for a code nobody remembered to add. A
 * new reason code belongs in this array, and the compiler says nothing if it is
 * missing -- but the next duplicate does not reach the wire.
 */
/* Read-aloud's frames (REQ-291-295, ARCH-111): the capability after
 * authentication, and the download of one message's speech. */
/* Image previews (ARCH-137): the four frames, each field through and back; a
 * frame a byte short is refused. */
/* PREVIEW_PAGE and PREVIEW_PAGE_INFO there and back, and one cut short refused. */
static void test_page_frames(void) {
    uint8_t frame[256];
    {
        ocw_preview_page in = { 81, 7 };
        ROUNDTRIP(ocw_encode_preview_page(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PREVIEW_PAGE, h, p);
        ocw_preview_page out;
        CHECK(ocw_decode_preview_page(&p, &out) == OCW_OK && out.attachment_id == 81 && out.page == 7);
    }
    {
        ocw_preview_page_info in = { 81, 7, 12, 1236, 1600, ocw_slice_str("image/png"), 54321 };
        ROUNDTRIP(ocw_encode_preview_page_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PREVIEW_PAGE_INFO, h, p);
        ocw_rbuf cut = p;
        ocw_preview_page_info out;
        CHECK(ocw_decode_preview_page_info(&p, &out) == OCW_OK && out.attachment_id == 81 && out.page == 7 && out.pages == 12 &&
              out.width == 1236 && out.height == 1600 && slice_eq_str(out.mime, "image/png") && out.total_size == 54321);
        cut.len -= 1;
        CHECK(ocw_decode_preview_page_info(&cut, &out) == OCW_E_MALFORMED);
    }
}

static void test_preview_frames(void) {
    static uint8_t frame[2048];
    {
        ocw_preview_begin in = { 81, OCW_PREVIEW_RUNG_EXPANDED_WIRE };
        ROUNDTRIP(ocw_encode_preview_begin(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PREVIEW_BEGIN, h, p);
        ocw_preview_begin out;
        CHECK(ocw_decode_preview_begin(&p, &out) == OCW_OK && out.attachment_id == 81 && out.rung == 2);
    }
    {
        ocw_preview_info in = { 81, 1, 480, 360, ocw_slice_str("image/webp"), 12345 };
        ROUNDTRIP(ocw_encode_preview_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PREVIEW_INFO, h, p);
        ocw_preview_info out;
        CHECK(ocw_decode_preview_info(&p, &out) == OCW_OK);
        CHECK(out.attachment_id == 81 && out.rung == 1 && out.width == 480 && out.height == 360 &&
              out.total_size == 12345 && out.mime.len == 10 && memcmp(out.mime.ptr, "image/webp", 10) == 0);
    }
    {
        uint8_t data[300];
        for (size_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 7);
        ocw_preview_chunk in = { 81, 2, 4, { data, sizeof data } };
        ROUNDTRIP(ocw_encode_preview_chunk(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PREVIEW_CHUNK, h, p);
        ocw_preview_chunk out;
        CHECK(ocw_decode_preview_chunk(&p, &out) == OCW_OK);
        CHECK(out.attachment_id == 81 && out.rung == 2 && out.seq == 4 && out.data.len == sizeof data &&
              memcmp(out.data.ptr, data, sizeof data) == 0);
    }
    {
        ocw_preview_end in = { 81, 1 };
        ROUNDTRIP(ocw_encode_preview_end(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PREVIEW_END, h, p);
        ocw_preview_end out;
        CHECK(ocw_decode_preview_end(&p, &out) == OCW_OK && out.attachment_id == 81 && out.rung == 1);
    }
    {
        ocw_preview_begin in = { 81, 1 };
        ROUNDTRIP(ocw_encode_preview_begin(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PREVIEW_BEGIN, h, p);
        p.len -= 1;                                   /* the rung's byte missing */
        ocw_preview_begin out;
        CHECK(ocw_decode_preview_begin(&p, &out) == OCW_E_MALFORMED);
    }
}

/* The scope catalog (docs/details/API.md §2): every scope has a name and words
 * for the owner choosing it; a list is taken in the catalog's order, each once,
 * and refused for a name outside it or a separator that is not one space. */
static void test_scope_catalog(void) {
    CHECK(ocw_scope_count() == 42 && ocw_scope_count() <= OCW_SCOPES_MAX);
    /* An app's bot's: opening DMs, joining channels, posting where it is not. */
    for (size_t i = 28; i < 32; i++) CHECK(ocw_scope_at(i) && ocw_scope_at(i)->desc && ocw_scope_at(i)->desc[0]);
    CHECK(strcmp(ocw_scope_at(28)->name, "im:write") == 0 && strcmp(ocw_scope_at(31)->name, "chat:write.public") == 0);
    /* A bot's DMs listed and read, after them. */
    CHECK(strcmp(ocw_scope_at(32)->name, "im:read") == 0 && strcmp(ocw_scope_at(33)->name, "mpim:read") == 0 &&
          strcmp(ocw_scope_at(34)->name, "mpim:history") == 0 && ocw_scope_at(34)->desc[0]);
    /* The scopes tokens already hold keep their names, places and words. */
    static const char *const BEFORE[] = { "chat:write", "channels:read", "channels:history", "groups:read",
        "groups:history", "im:history", "users:read", "users:read.email", "reactions:read", "reactions:write",
        "app_mentions:read", "commands", "links:read", "links:write" };
    for (size_t i = 0; i < sizeof BEFORE / sizeof BEFORE[0]; i++)
        CHECK(ocw_scope_at(i) && strcmp(ocw_scope_at(i)->name, BEFORE[i]) == 0);
    CHECK(strcmp(ocw_scope_at(0)->desc, "Post and edit its own messages in channels it is in") == 0);
    CHECK(strcmp(ocw_scope_at(4)->desc, "Read messages in private channels it is in") == 0);
    /* The HTTP API's own. */
    CHECK(ocw_scope_find("channels:manage", 15) && ocw_scope_find("files:write", 11) && ocw_scope_find("emoji:read", 10));
    /* What a token holds, checked by whole name. */
    CHECK(ocw_scopes_has("chat:write files:read", "files:read"));
    CHECK(ocw_scopes_has("chat:write files:read", "chat:write"));
    CHECK(!ocw_scopes_has("chat:write files:read", "files:write"));
    CHECK(!ocw_scopes_has("chat:writer", "chat:write"));
    CHECK(!ocw_scopes_has("", "chat:write") && !ocw_scopes_has(NULL, "chat:write") && !ocw_scopes_has("chat:write", ""));
    for (size_t i = 0; i < ocw_scope_count(); i++) {
        const ocw_scope *sc = ocw_scope_at(i);
        CHECK(sc && sc->name && sc->name[0] && sc->desc && sc->desc[0]);
        CHECK(sc && ocw_scope_find(sc->name, strlen(sc->name)) == sc);
        CHECK(sc && !strchr(sc->name, ' '));
    }
    CHECK(ocw_scope_at(ocw_scope_count()) == NULL);
    CHECK(ocw_scope_find("chat:writ", 9) == NULL);
    char out[512];
    CHECK(ocw_scopes_normalize("im:history chat:write chat:write", 32, out, sizeof out) == 0 &&
          strcmp(out, "chat:write im:history") == 0);   /* contract: the stored and wire form of a token's scopes */
    CHECK(ocw_scopes_normalize("", 0, out, sizeof out) == 0 && out[0] == '\0');
    CHECK(ocw_scopes_normalize("chat:write admin", 16, out, sizeof out) == -1);
    CHECK(ocw_scopes_normalize("chat:write  im:history", 22, out, sizeof out) == -1);
    CHECK(ocw_scopes_normalize(" chat:write", 11, out, sizeof out) == -1);
    CHECK(ocw_scopes_normalize("chat:write ", 11, out, sizeof out) == -1);
    CHECK(ocw_scopes_normalize("chat:write", 10, out, 5) == -1);
}

/* Agents and their tokens: every frame through and back, and the roster's
 * agent bit beside the workspace sender's. */
static void test_agent_frames(void) {
    static uint8_t frame[4096];
    {
        ocw_create_agent in = { ocw_slice_str("Helper"), ocw_slice_str("CI"), ocw_slice_str("chat:write im:history") };
        ROUNDTRIP(ocw_encode_create_agent(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CREATE_AGENT, h, p);
        ocw_create_agent out;
        CHECK(ocw_decode_create_agent(&p, &out) == OCW_OK && out.name.len == 6 && out.token_name.len == 2 &&
              out.scopes.len == 21 && memcmp(out.scopes.ptr, "chat:write im:history", 21) == 0);
    }
    {
        ocw_agent_token in = { 7, 9, ocw_slice_str("ocpt_abc"), ocw_slice_str("chat:write") };
        ROUNDTRIP(ocw_encode_agent_token(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AGENT_TOKEN, h, p);
        ocw_agent_token out;
        CHECK(ocw_decode_agent_token(&p, &out) == OCW_OK && out.agent_id == 7 && out.token_id == 9 &&
              out.token.len == 8 && out.scopes.len == 10);
    }
    {
        ocw_remove_agent in = { 7 };
        ROUNDTRIP(ocw_encode_remove_agent(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_REMOVE_AGENT, h, p);
        ocw_remove_agent out;
        CHECK(ocw_decode_remove_agent(&p, &out) == OCW_OK && out.agent_id == 7);
    }
    {
        ocw_mint_agent_token in = { 7, ocw_slice_str("laptop"), ocw_slice_str("im:history") };
        ROUNDTRIP(ocw_encode_mint_agent_token(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MINT_AGENT_TOKEN, h, p);
        ocw_mint_agent_token out;
        CHECK(ocw_decode_mint_agent_token(&p, &out) == OCW_OK && out.agent_id == 7 && out.name.len == 6 && out.scopes.len == 10);
    }
    {
        ocw_list_agent_tokens in = { 7 };
        ROUNDTRIP(ocw_encode_list_agent_tokens(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_AGENT_TOKENS, h, p);
        ocw_list_agent_tokens out;
        CHECK(ocw_decode_list_agent_tokens(&p, &out) == OCW_OK && out.agent_id == 7);
    }
    {
        ocw_agent_token_entry ents[2] = {
            { 1, ocw_slice_str("first"), ocw_slice_str("chat:write"), 3, 100, 0, ocw_slice_str("") },
            { 2, ocw_slice_str("laptop"), ocw_slice_str(""), 3, 200, 300, ocw_slice_str("192.0.2.7") },
        };
        ocw_agent_token_list in = { 7, 2, ents };
        ROUNDTRIP(ocw_encode_agent_token_list(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AGENT_TOKEN_LIST, h, p);
        ocw_agent_token_entry out[1];
        uint16_t n = 0;
        uint64_t aid = 0;
        CHECK(ocw_decode_agent_token_list(&p, &aid, out, 1, &n) == OCW_OK && aid == 7 && n == 2);   /* past the cap: read, dropped */
        CHECK(out[0].token_id == 1 && out[0].created_by == 3 && out[0].created_at_ms == 100 && out[0].name.len == 5);
    }
    {
        ocw_revoke_agent_token in = { 7, 2 };
        ROUNDTRIP(ocw_encode_revoke_agent_token(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_REVOKE_AGENT_TOKEN, h, p);
        ocw_revoke_agent_token out;
        CHECK(ocw_decode_revoke_agent_token(&p, &out) == OCW_OK && out.agent_id == 7 && out.token_id == 2);
    }
    {
        /* The agent bit rides the roster's flags byte: same layout, same version. */
        ocw_user_list_entry e[2];
        memset(e, 0, sizeof e);
        e[0].user_id = 5; e[0].flags = OCW_USER_AGENT;
        e[1].user_id = 6; e[1].flags = OCW_USER_SYSTEM;
        ocw_user_list in = { 2, e };
        ROUNDTRIP(ocw_encode_user_list(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_USER_LIST, h, p);
        ocw_user_list_entry out[2];
        uint16_t n = 0;
        CHECK(ocw_decode_user_list(&p, out, 2, &n) == OCW_OK && n == 2);
        CHECK(out[0].flags == OCW_USER_AGENT && out[1].flags == OCW_USER_SYSTEM);
        CHECK((OCW_USER_AGENT & OCW_USER_SYSTEM) == 0);
    }
}

/* A person's AI clients (AUTH.md §8.13): every frame through and back, and
 * `via` on BROADCAST and THREAD_REPLY at version 51. */
static void test_connection_frames(void) {
    static uint8_t frame[4096];
    CHECK(OCW_PROTOCOL_VERSION >= 51);   /* `via` since 51 */
    {
        ocw_connection_code in = { ocw_slice_str("bcdf-ghjk") };
        ROUNDTRIP(ocw_encode_connection_code(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CONNECTION_CODE, h, p);
        ocw_connection_code out;
        CHECK(ocw_decode_connection_code(&p, &out) == OCW_OK && slice_eq_str(out.code, "bcdf-ghjk"));
    }
    {
        ocw_connection_request in = { ocw_slice_str("BCDFGHJK"), ocw_slice_str("Desk AI"), ocw_slice_str("http://127.0.0.1:5000/cb") };
        ROUNDTRIP(ocw_encode_connection_request(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CONNECTION_REQUEST, h, p);
        ocw_connection_request out;
        CHECK(ocw_decode_connection_request(&p, &out) == OCW_OK && slice_eq_str(out.client_name, "Desk AI") &&
              slice_eq_str(out.redirect_uri, "http://127.0.0.1:5000/cb") && slice_eq_str(out.code, "BCDFGHJK"));
    }
    {
        ocw_connection_decide in = { ocw_slice_str("BCDFGHJK"), 1, 90 };
        ROUNDTRIP(ocw_encode_connection_decide(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CONNECTION_DECIDE, h, p);
        ocw_connection_decide out;
        CHECK(ocw_decode_connection_decide(&p, &out) == OCW_OK && out.approve == 1 && out.lifetime_days == 90);
    }
    {
        ocw_connection_decided in = { 0, ocw_slice_str("Desk AI") };
        ROUNDTRIP(ocw_encode_connection_decided(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CONNECTION_DECIDED, h, p);
        ocw_connection_decided out;
        CHECK(ocw_decode_connection_decided(&p, &out) == OCW_OK && out.approved == 0 && slice_eq_str(out.client_name, "Desk AI"));
    }
    {
        ocw_list_connections in = { 1 };
        ROUNDTRIP(ocw_encode_list_connections(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LIST_CONNECTIONS, h, p);
        ocw_list_connections out;
        CHECK(ocw_decode_list_connections(&p, &out) == OCW_OK && out.all == 1);
    }
    {
        ocw_connection_entry ents[2] = {
            { 11, 5, ocw_slice_str("Ann"), ocw_slice_str("Desk AI"), 100, 200, 0, 0 },
            { 12, 6, ocw_slice_str("Bo"), ocw_slice_str("Notes"), 300, 0, 400, 30 },
        };
        ocw_connection_list in = { 1, 2, ents };
        ROUNDTRIP(ocw_encode_connection_list(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CONNECTION_LIST, h, p);
        ocw_connection_entry out[1];
        uint16_t n = 0;
        uint8_t all = 0;
        CHECK(ocw_decode_connection_list(&p, &all, out, 1, &n) == OCW_OK && all == 1 && n == 2);   /* past the cap: read, dropped */
        CHECK(out[0].connection_id == 11 && out[0].user_id == 5 && out[0].last_used_at_ms == 200 && out[0].expires_at_ms == 0);
    }
    {
        ocw_revoke_connection in = { 12, 1 };
        ROUNDTRIP(ocw_encode_revoke_connection(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_REVOKE_CONNECTION, h, p);
        ocw_revoke_connection out;
        CHECK(ocw_decode_revoke_connection(&p, &out) == OCW_OK && out.connection_id == 12 && out.all == 1);
    }
    {
        ocw_connection_decide in = { ocw_slice_str("X"), 1, 30 };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_connection_decide(&w, OCW_PROTOCOL_VERSION, &in) == OCW_OK);
        frame[OCW_HEADER_SIZE + 3] = 2;   /* `approve` is a flag */
        ocw_header h; ocw_rbuf p; ocw_connection_decide out;
        CHECK(ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK && ocw_decode_connection_decide(&p, &out) == OCW_E_MALFORMED);
    }
    {
        ocw_broadcast in = { 9, 7, 42, 1000, 0, ocw_slice_str("drafted for you"), 0, {{0}}, {0}, 0, 0, 0, ocw_slice_str("Desk AI"), {0} };
        ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK && slice_eq_str(out.via, "Desk AI") && slice_eq_str(out.body, "drafted for you"));
    }
    {
        ocw_thread_reply in = { .message_id = 10, .channel_id = 7, .parent_id = 9, .author_id = 42, .server_time = 1,
                               .reply_count = 1, .body = ocw_slice_str("ok"), .via = ocw_slice_str("Desk AI"),
                               .kind = OCW_MSG_KIND_CALL, .call_id = 77 };
        ROUNDTRIP(ocw_encode_thread_reply(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_REPLY, h, p);
        ocw_thread_reply out = {0};
        CHECK(ocw_decode_thread_reply(&p, &out) == OCW_OK && slice_eq_str(out.via, "Desk AI") && slice_eq_str(out.body, "ok"));
        CHECK(out.kind == OCW_MSG_KIND_CALL && out.call_id == 77);   /* 58: a call's card in a thread */
    }
}

/* Outgoing webhooks: every frame through and back; a create naming more
 * channels than a webhook takes is refused. */
/* A build's release notes, asked of the client's own daemon (CLIENT.md). */
static void test_release_notes_frames(void) {
    static uint8_t frame[OCW_MAX_FRAME_SIZE];
    {
        ocw_release_notes_get in = { ocw_slice_str("0eb632b") };
        ROUNDTRIP(ocw_encode_release_notes_get(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_RELEASE_NOTES_GET, h, p);
        ocw_release_notes_get out;
        CHECK(ocw_decode_release_notes_get(&p, &out) == OCW_OK && slice_eq_str(out.build_id, "0eb632b"));
    }
    {
        ocw_release_notes in = { ocw_slice_str("0eb632b"), 200, ocw_slice_str("{\"release\":21}") };
        ROUNDTRIP(ocw_encode_release_notes(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_RELEASE_NOTES, h, p);
        ocw_release_notes out;
        CHECK(ocw_decode_release_notes(&p, &out) == OCW_OK && slice_eq_str(out.build_id, "0eb632b") &&
              out.status == 200 && slice_eq_str(out.body, "{\"release\":21}"));
    }
    /* A build id is a plain token: empty, too long, or with a slash or a space,
     * it is refused. */
    static const char *const BAD[] = { "", "a/b", "a b", "../x",
        "0123456789012345678901234567890123456789012345678901234567890123456789" };
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++) {
        uint8_t raw[256]; ocw_wbuf w2; ocw_wbuf_init(&w2, raw, sizeof raw);
        ocw_w_str(&w2, ocw_slice_str(BAD[i]));
        ocw_rbuf p2; ocw_rbuf_init(&p2, raw, w2.len);
        ocw_release_notes_get out;
        CHECK(ocw_decode_release_notes_get(&p2, &out) == OCW_E_MALFORMED);
    }
    /* A body larger than a frame can carry is not encoded. */
    {
        static char big[OCW_RELEASE_NOTES_MAX + 1];
        memset(big, 'x', sizeof big);
        ocw_release_notes in = { ocw_slice_str("b"), 200, { (const uint8_t *)big, sizeof big } };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_release_notes(&w, OCW_PROTOCOL_VERSION, &in) != OCW_OK);
    }
}

/* The app frames carry what they were given, and refuse a package piece that
 * runs past its total or a total over the cap, either way. */
static void test_app_frames(void) {
    static uint8_t frame[OCW_MAX_FRAME_SIZE];
    static uint8_t piece[OCW_APP_PIECE];
    memset(piece, 0xA5, sizeof piece);
    {
        ocw_app_upload in = { 70000, 10000, { piece, OCW_APP_PIECE } };
        ROUNDTRIP(ocw_encode_app_upload(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_UPLOAD, h, p);
        ocw_app_upload out;
        CHECK(ocw_decode_app_upload(&p, &out) == OCW_OK && out.total == 70000 && out.offset == 10000 &&
              out.data.len == OCW_APP_PIECE && out.data.ptr[OCW_APP_PIECE - 1] == 0xA5);
    }
    {
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        ocw_app_upload past = { 100, 90, { piece, 20 } }, big = { OCW_APP_PACKAGE_MAX + 1, 0, { piece, 1 } };
        CHECK(ocw_encode_app_upload(&w, OCW_PROTOCOL_VERSION, &past) != OCW_OK);
        CHECK(ocw_encode_app_upload(&w, OCW_PROTOCOL_VERSION, &big) != OCW_OK);
        /* Written by hand, as a peer could: refused on decode. */
        uint8_t raw[32] = { 0, 0, 0, 100, 0, 0, 0, 90, 0, 0, 0, 20 };
        ocw_rbuf r = { raw, 12 + 20, 0, 0 };
        ocw_app_upload out;
        CHECK(ocw_decode_app_upload(&r, &out) == OCW_E_MALFORMED);
    }
    {
        ocw_app_info in = { 7, 1, 1, 0, ocw_slice_str("standup"), ocw_slice_str("Standup"), ocw_slice_str("1.1.0"),
                            ocw_slice_str("1.0.0"), ocw_slice_str("{\"schema\":1}"), ocw_slice_str("ab:cd"), 40, 3, 1000, 0,
                            ocw_slice_str("API_KEY OTHER"), 1 };
        ROUNDTRIP(ocw_encode_app_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_INFO, h, p);
        ocw_app_info out;
        CHECK(ocw_decode_app_info(&p, &out) == OCW_OK && out.id == 7 && out.pending && out.update && !out.runtime_on &&
              out.app_key.len == 7 && out.installed_version.len == 5 && out.manifest.len == 12 && out.bot_user_id == 40 &&
              out.by == 3 && out.at_ms == 1000 && out.secrets_set.len == 13 && out.hook_set == 1);
    }
    {
        ocw_apps_end in = { 3 };
        ROUNDTRIP(ocw_encode_apps_end(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APPS_END, h, p);
        ocw_apps_end out;
        CHECK(ocw_decode_apps_end(&p, &out) == OCW_OK && out.count == 3);
    }
    {
        ROUNDTRIP(ocw_encode_list_apps(&w, OCW_PROTOCOL_VERSION), OCW_MSG_LIST_APPS, h, p);
        CHECK(p.len == 0);
    }
    {
        ocw_decide_app in = { 9, 1 };
        ROUNDTRIP(ocw_encode_decide_app(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DECIDE_APP, h, p);
        ocw_decide_app out;
        CHECK(ocw_decode_decide_app(&p, &out) == OCW_OK && out.pending_id == 9 && out.approve == 1);
    }
    {
        ocw_uninstall_app in = { 11 };
        ROUNDTRIP(ocw_encode_uninstall_app(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_UNINSTALL_APP, h, p);
        ocw_uninstall_app out;
        CHECK(ocw_decode_uninstall_app(&p, &out) == OCW_OK && out.install_id == 11);
    }
    {
        ocw_app_secrets in = { 11, ocw_slice_str("ocpt_bot"), ocw_slice_str(""), ocw_slice_str("00ff"), ocw_slice_str("c1c1") };
        ROUNDTRIP(ocw_encode_app_secrets(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_SECRETS, h, p);
        ocw_app_secrets out;
        CHECK(ocw_decode_app_secrets(&p, &out) == OCW_OK && out.install_id == 11 && out.bot_token.len == 8 &&
              out.app_level_token.len == 0 && out.signing_secret.len == 4 && out.client_secret.len == 4);
    }
    {
        ocw_set_app_runtime in = { 11, 1 };
        ROUNDTRIP(ocw_encode_set_app_runtime(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_APP_RUNTIME, h, p);
        ocw_set_app_runtime out;
        CHECK(ocw_decode_set_app_runtime(&p, &out) == OCW_OK && out.install_id == 11 && out.on == 1);
    }
    {
        ocw_app_delegate in = { OCW_APP_DELEGATE_ADD, ocw_slice_str("-----BEGIN PUBLIC KEY-----") };
        ROUNDTRIP(ocw_encode_app_delegate(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_DELEGATE, h, p);
        ocw_app_delegate out;
        CHECK(ocw_decode_app_delegate(&p, &out) == OCW_OK && out.op == OCW_APP_DELEGATE_ADD && out.text.len == 26);
    }
    {
        ocw_app_delegate_entry e[2] = { { ocw_slice_str("aa:bb"), 5, 1 }, { ocw_slice_str("cc:dd"), 6, 0 } };
        ocw_app_delegates in = { 2, e };
        ROUNDTRIP(ocw_encode_app_delegates(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_DELEGATES, h, p);
        ocw_app_delegate_entry out[2];
        uint16_t n = 0;
        CHECK(ocw_decode_app_delegates(&p, out, 2, &n) == OCW_OK && n == 2 && out[0].trusted && !out[1].trusted &&
              out[1].added_ms == 6 && out[1].fingerprint.len == 5);
    }
    {
        ocw_app_refused in = { ocw_slice_str("it is not signed") };
        ROUNDTRIP(ocw_encode_app_refused(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_REFUSED, h, p);
        ocw_app_refused out;
        CHECK(ocw_decode_app_refused(&p, &out) == OCW_OK && out.reason.len == 16);
    }
    {
        ocw_app_commands_get in = { 42 };
        ROUNDTRIP(ocw_encode_app_commands_get(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_COMMANDS_GET, h, p);
        ocw_app_commands_get out;
        CHECK(ocw_decode_app_commands_get(&p, &out) == OCW_OK && out.channel_id == 42);
    }
    {
        ocw_app_command_entry e[2] = {
            { 5, 9, OCW_APP_RUN_COMMAND, 1, 0, ocw_slice_str("standup"), ocw_slice_str("Standup"), ocw_slice_str("standup"),
              ocw_slice_str(""), ocw_slice_str("Post an update"), ocw_slice_str("[today]") },
            { 5, 9, OCW_APP_RUN_GLOBAL, 0, 1, ocw_slice_str("standup"), ocw_slice_str("Standup"), ocw_slice_str("New update"),
              ocw_slice_str("new_update"), ocw_slice_str(""), ocw_slice_str("") },
        };
        ocw_app_commands in = { 42, 2, e };
        ROUNDTRIP(ocw_encode_app_commands(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_COMMANDS, h, p);
        ocw_app_command_entry out[2];
        uint64_t ch = 0; uint16_t n = 0;
        CHECK(ocw_decode_app_commands(&p, &ch, out, 2, &n) == OCW_OK && ch == 42 && n == 2 && out[0].alias &&
              out[0].install_id == 5 && out[0].bot_user_id == 9 && out[0].usage_hint.len == 7 && out[1].kind == OCW_APP_RUN_GLOBAL &&
              out[1].channel_scoped && out[1].callback_id.len == 10 && out[1].description.len == 0);
        CHECK(ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK);
        memset(out, 0, sizeof out);
        CHECK(ocw_decode_app_commands(&p, &ch, out, 1, &n) == OCW_OK && n == 2 && out[0].alias && out[1].install_id == 0);   /* what fits */
    }
    {
        ocw_app_run in = { 42, 7, 0, 0, OCW_APP_RUN_COMMAND, ocw_slice_str("/standup today") };
        ROUNDTRIP(ocw_encode_app_run(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_RUN, h, p);
        ocw_app_run out;
        CHECK(ocw_decode_app_run(&p, &out) == OCW_OK && out.channel_id == 42 && out.thread_root == 7 &&
              out.kind == OCW_APP_RUN_COMMAND && out.text.len == 14);
        frame[OCW_HEADER_SIZE + 32] = 9;                              /* no such kind */
        CHECK(ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK);
        CHECK(ocw_decode_app_run(&p, &out) == OCW_E_MALFORMED);
    }
    {   /* interactions and views */
        ocw_app_action in = { OCW_APP_SURFACE_VIEW, 0, 0, 9, 3, -1, ocw_slice_str("w\nc") };
        ROUNDTRIP(ocw_encode_app_action(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_ACTION, h, p);
        ocw_app_action out;
        CHECK(ocw_decode_app_action(&p, &out) == OCW_OK && out.surface == OCW_APP_SURFACE_VIEW && out.view_id == 9 &&
              out.block == 3 && out.el == -1 && out.value.len == 3);
    }
    {   /* an external select's options: asked for, answered */
        ocw_app_options_get in = { 77, OCW_APP_SURFACE_MESSAGE, 4, 12, 0, 1, 0, ocw_slice_str("ap") };
        ROUNDTRIP(ocw_encode_app_options_get(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_OPTIONS_GET, h, p);
        ocw_app_options_get out;
        CHECK(ocw_decode_app_options_get(&p, &out) == OCW_OK && out.request == 77 && out.surface == OCW_APP_SURFACE_MESSAGE &&
              out.channel_id == 4 && out.message_id == 12 && out.block == 1 && out.el == 0 && out.query.len == 2 &&
              !memcmp(out.query.ptr, "ap", 2));
    }
    {
        ocw_app_options ain = { 77, ocw_slice_str("{\"options\":[]}"), ocw_slice_str("") };
        ROUNDTRIP(ocw_encode_app_options(&w, OCW_PROTOCOL_VERSION, &ain), OCW_MSG_APP_OPTIONS, h, p);
        ocw_app_options aout;
        CHECK(ocw_decode_app_options(&p, &aout) == OCW_OK && aout.request == 77 && aout.options.len == 14 && aout.error.len == 0);
    }
    {
        ocw_app_options ain = { 78, ocw_slice_str(""), ocw_slice_str("Shop did not answer in time.") };
        ROUNDTRIP(ocw_encode_app_options(&w, OCW_PROTOCOL_VERSION, &ain), OCW_MSG_APP_OPTIONS, h, p);
        ocw_app_options aout;
        CHECK(ocw_decode_app_options(&p, &aout) == OCW_OK && aout.request == 78 && aout.options.len == 0 && aout.error.len == 28);
    }
    {
        ocw_app_view vin = { OCW_APP_VIEW_ERRORS, 9, 2, 5, ocw_slice_str("Standup"), ocw_slice_str(""), ocw_slice_str("{\"b\":\"x\"}") };
        ROUNDTRIP(ocw_encode_app_view(&w, OCW_PROTOCOL_VERSION, &vin), OCW_MSG_APP_VIEW, h, p);
        ocw_app_view vout;
        CHECK(ocw_decode_app_view(&p, &vout) == OCW_OK && vout.op == OCW_APP_VIEW_ERRORS && vout.view_id == 9 && vout.install_id == 2 &&
              vout.bot_user_id == 5 && vout.app_name.len == 7 && vout.errors.len == 9);
        /* An op past the last is no view. */
        vin.op = OCW_APP_VIEW_HOME + 1;
        ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_app_view(&w, OCW_PROTOCOL_VERSION, &vin) == OCW_OK && ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK &&
              ocw_decode_app_view(&p, &vout) == OCW_E_MALFORMED);
    }
    {
        ocw_app_view_submit sin = { 9, 0, ocw_slice_str("0\x1f" "0\x1f" "hi") };
        ROUNDTRIP(ocw_encode_app_view_submit(&w, OCW_PROTOCOL_VERSION, &sin), OCW_MSG_APP_VIEW_SUBMIT, h, p);
        ocw_app_view_submit sout;
        CHECK(ocw_decode_app_view_submit(&p, &sout) == OCW_OK && sout.view_id == 9 && !sout.closed && sout.values.len == 6);
    }
    {
        ocw_app_home_get hin = { 5 };
        ROUNDTRIP(ocw_encode_app_home_get(&w, OCW_PROTOCOL_VERSION, &hin), OCW_MSG_APP_HOME_GET, h, p);
        ocw_app_home_get hout;
        CHECK(ocw_decode_app_home_get(&p, &hout) == OCW_OK && hout.bot_user_id == 5);
    }
    {
        /* An app's secret, set and removed; one too long is not sent, nor a nameless one taken. */
        ocw_set_app_secret sin = { 4, ocw_slice_str("API_KEY"), ocw_slice_str("s3cret") };
        ROUNDTRIP(ocw_encode_set_app_secret(&w, OCW_PROTOCOL_VERSION, &sin), OCW_MSG_SET_APP_SECRET, h, p);
        ocw_set_app_secret sout;
        CHECK(ocw_decode_set_app_secret(&p, &sout) == OCW_OK && sout.install_id == 4 && sout.name.len == 7 && sout.value.len == 6);
        static char big[OCW_APP_SECRET_VALUE_MAX + 2];
        memset(big, 'x', sizeof big - 1);
        ocw_set_app_secret huge = { 4, ocw_slice_str("API_KEY"), ocw_slice_str(big) };
        ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_set_app_secret(&w, OCW_PROTOCOL_VERSION, &huge) == OCW_E_TOO_LARGE);
        ocw_set_app_secret noname = { 4, ocw_slice_str(""), ocw_slice_str("") };
        ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_set_app_secret(&w, OCW_PROTOCOL_VERSION, &noname) == OCW_OK && ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK &&
              ocw_decode_set_app_secret(&p, &sout) == OCW_E_MALFORMED);
    }
    {
        ocw_rotate_app_hook rin = { 4 };
        ROUNDTRIP(ocw_encode_rotate_app_hook(&w, OCW_PROTOCOL_VERSION, &rin), OCW_MSG_ROTATE_APP_HOOK, h, p);
        ocw_rotate_app_hook rout;
        CHECK(ocw_decode_rotate_app_hook(&p, &rout) == OCW_OK && rout.install_id == 4);
    }
    {
        ocw_rotate_app_client_secret cin = { 6 };
        ROUNDTRIP(ocw_encode_rotate_app_client_secret(&w, OCW_PROTOCOL_VERSION, &cin), OCW_MSG_ROTATE_APP_CLIENT_SECRET, h, p);
        ocw_rotate_app_client_secret cout;
        CHECK(ocw_decode_rotate_app_client_secret(&p, &cout) == OCW_OK && cout.install_id == 6);
    }
    {
        ocw_app_hook hkin = { 4, ocw_slice_str("https://chat.example/hooks/ab") };
        ROUNDTRIP(ocw_encode_app_hook(&w, OCW_PROTOCOL_VERSION, &hkin), OCW_MSG_APP_HOOK, h, p);
        ocw_app_hook hkout;
        CHECK(ocw_decode_app_hook(&p, &hkout) == OCW_OK && hkout.install_id == 4 && hkout.url.len == 29);
    }
    {
        ocw_app_links_get gin = { 1 };
        ROUNDTRIP(ocw_encode_app_links_get(&w, OCW_PROTOCOL_VERSION, &gin), OCW_MSG_APP_LINKS_GET, h, p);
        ocw_app_links_get gout;
        CHECK(ocw_decode_app_links_get(&p, &gout) == OCW_OK && gout.all == 1);
    }
    {
        ocw_app_link_entry le[2] = { { 4, 9, 1000, ocw_slice_str("github"), ocw_slice_str("Deploys"), ocw_slice_str("Ada") },
                                     { 4, 10, 2000, ocw_slice_str("jira"), ocw_slice_str("Deploys"), ocw_slice_str("Bo") } };
        ocw_app_links lin = { 1, 2, le };
        ROUNDTRIP(ocw_encode_app_links(&w, OCW_PROTOCOL_VERSION, &lin), OCW_MSG_APP_LINKS, h, p);
        ocw_app_link_entry lout[2];
        uint8_t all = 0;
        uint16_t ln = 0;
        CHECK(ocw_decode_app_links(&p, &all, lout, 2, &ln) == OCW_OK && all == 1 && ln == 2 && lout[1].user_id == 10 &&
              lout[1].provider.len == 4 && lout[0].user_name.len == 3);
    }
    {
        ocw_app_link_revoke vin = { 4, 9, ocw_slice_str("github") };
        ROUNDTRIP(ocw_encode_app_link_revoke(&w, OCW_PROTOCOL_VERSION, &vin), OCW_MSG_APP_LINK_REVOKE, h, p);
        ocw_app_link_revoke vout;
        CHECK(ocw_decode_app_link_revoke(&p, &vout) == OCW_OK && vout.install_id == 4 && vout.user_id == 9 && vout.provider.len == 6);
    }
    {   /* The apps acting as me (APPS.md §4): asked for, listed, one ended. */
        ROUNDTRIP(ocw_encode_app_grants_get(&w, OCW_PROTOCOL_VERSION), OCW_MSG_APP_GRANTS_GET, h, p);
        CHECK(ocw_decode_app_grants_get(&p) == OCW_OK);
    }
    {
        ocw_app_grant_entry ge[2] = { { 4, 1000, 0, ocw_slice_str("Standup"), ocw_slice_str("reminders:write todos:read") },
                                      { 6, 2000, 3000, ocw_slice_str("Ops"), ocw_slice_str("users:write") } };
        ocw_app_grants gin = { 2, ge };
        ROUNDTRIP(ocw_encode_app_grants(&w, OCW_PROTOCOL_VERSION, &gin), OCW_MSG_APP_GRANTS, h, p);
        ocw_app_grant_entry gout[2];
        uint16_t gn = 0;
        CHECK(ocw_decode_app_grants(&p, gout, 2, &gn) == OCW_OK && gn == 2 && gout[0].install_id == 4 && gout[1].used_ms == 3000 &&
              gout[0].scopes.len == 26 && gout[1].app_name.len == 3);
    }
    {   /* More than the reader holds: what it holds, never a count past it. */
        ocw_app_grant_entry ge[2] = { { 4, 1000, 0, ocw_slice_str("Standup"), ocw_slice_str("todos:read") },
                                      { 6, 2000, 3000, ocw_slice_str("Ops"), ocw_slice_str("users:write") } };
        ocw_app_grants gin = { 2, ge };
        ocw_app_grant_entry gout[1];
        uint16_t gn = 0;
        ROUNDTRIP(ocw_encode_app_grants(&w, OCW_PROTOCOL_VERSION, &gin), OCW_MSG_APP_GRANTS, h, p);
        CHECK(ocw_decode_app_grants(&p, gout, 1, &gn) == OCW_OK && gn == 1 && gout[0].install_id == 4);
    }
    {
        ocw_app_grant_revoke rin = { 4 };
        ROUNDTRIP(ocw_encode_app_grant_revoke(&w, OCW_PROTOCOL_VERSION, &rin), OCW_MSG_APP_GRANT_REVOKE, h, p);
        ocw_app_grant_revoke rout;
        CHECK(ocw_decode_app_grant_revoke(&p, &rout) == OCW_OK && rout.install_id == 4);
    }
    {
        ocw_app_grant_revoke rout, zero = { 0 };
        ROUNDTRIP(ocw_encode_app_grant_revoke(&w, OCW_PROTOCOL_VERSION, &zero), OCW_MSG_APP_GRANT_REVOKE, h, p);
        CHECK(ocw_decode_app_grant_revoke(&p, &rout) == OCW_E_MALFORMED);   /* no install is install 0 */
    }
    {
        ocw_message_blocks in = { 42, 77, ocw_slice_str("[{\"type\":\"divider\"}]") };
        ROUNDTRIP(ocw_encode_message_blocks(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MESSAGE_BLOCKS, h, p);
        ocw_message_blocks out;
        CHECK(ocw_decode_message_blocks(&p, &out) == OCW_OK && out.channel_id == 42 && out.message_id == 77 && out.blocks.len == 20);
        ocw_message_blocks none = { 42, 77, ocw_slice_str("") };
        ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_message_blocks(&w, OCW_PROTOCOL_VERSION, &none) == OCW_OK &&
              ocw_parse_frame(frame, w.len, &h, &p) == OCW_OK && ocw_decode_message_blocks(&p, &out) == OCW_OK && out.blocks.len == 0);
    }
    {
        ocw_app_code in = { OCW_APP_CODE_APPROVE, ocw_slice_str("BCDF-GHJK") };
        ROUNDTRIP(ocw_encode_app_code(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_CODE, h, p);
        ocw_app_code out;
        CHECK(ocw_decode_app_code(&p, &out) == OCW_OK && out.op == OCW_APP_CODE_APPROVE && out.code.len == 9);
        uint8_t raw[8] = { 3, 0, 0 };
        ocw_rbuf r = { raw, 3, 0, 0 };
        CHECK(ocw_decode_app_code(&r, &out) == OCW_E_MALFORMED);
    }
    {
        ocw_app_code_info in = { ocw_slice_str("BCDFGHJK"), ocw_slice_str("https://svc.example/cb"),
                                 { 5, 1, 0, 0, ocw_slice_str("standup"), ocw_slice_str("Standup"), ocw_slice_str("1.0.0"),
                                   ocw_slice_str(""), ocw_slice_str("{\"schema\":1}"), ocw_slice_str(""), 0, 0, 0, 0, ocw_slice_str(""), 0 },
                                 ocw_slice_str("todos:read") };
        ROUNDTRIP(ocw_encode_app_code_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_APP_CODE_INFO, h, p);
        ocw_app_code_info out;
        CHECK(ocw_decode_app_code_info(&p, &out) == OCW_OK && out.code.len == 8 && out.redirect.len == 22 && out.app.id == 5 &&
              out.app.pending && out.app.app_key.len == 7 && out.app.manifest.len == 12 && out.user_scope.len == 10);
    }
    {   /* A message one person sees: its body and blocks together within a body's cap. */
        ocw_ephemeral in = { 99, 7, 13, 1700000000000ull, 41, ocw_slice_str("only you"), ocw_slice_str("[{\"type\":\"divider\"}]"), {0}, {0} };
        ROUNDTRIP(ocw_encode_ephemeral(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EPHEMERAL, h, p);
        ocw_ephemeral out;
        CHECK(ocw_decode_ephemeral(&p, &out) == OCW_OK && out.ephemeral_id == 99 && out.channel_id == 7 && out.author_id == 13 &&
              out.server_time == 1700000000000ull && out.thread_root == 41 && out.body.len == 8 && out.blocks.len == 20);
        static uint8_t big[OCW_MAX_BODY_SIZE];
        memset(big, 'a', sizeof big);
        ocw_ephemeral over = { 1, 1, 1, 1, 0, { big, sizeof big }, ocw_slice_str("x"), {0}, {0} };
        ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_ephemeral(&w, OCW_PROTOCOL_VERSION, &over) == OCW_E_TOO_LARGE);
    }
}

/* An app's post under another name and icon (version 104): BROADCAST's
 * icon beside its name, THREAD_REPLY's and EPHEMERAL's name and icon; an
 * icon longer than any a post takes is malformed. */
static void test_author_face_frames(void) {
    static uint8_t frame[4096];
    CHECK(OCW_PROTOCOL_VERSION >= 104);
    {
        ocw_broadcast in = { 9, 7, 42, 1000, 0, ocw_slice_str("status"), 0, {{0}}, ocw_slice_str("Ops Bot"), 0, 0, 0, {0},
                             ocw_slice_str(":fire:") };
        ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK && slice_eq_str(out.author_name, "Ops Bot") &&
              slice_eq_str(out.author_icon, ":fire:") && slice_eq_str(out.body, "status"));
    }
    {   /* None: both empty. */
        ocw_broadcast in = { 9, 7, 42, 1000, 0, ocw_slice_str("plain"), 0, {{0}}, {0}, 0, 0, 0, {0}, {0} };
        ROUNDTRIP(ocw_encode_broadcast(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BROADCAST, h, p);
        ocw_broadcast out;
        CHECK(ocw_decode_broadcast(&p, &out) == OCW_OK && out.author_name.len == 0 && out.author_icon.len == 0);
    }
    {
        ocw_thread_reply in = { .message_id = 11, .channel_id = 7, .parent_id = 9, .author_id = 42, .server_time = 1001,
                                .reply_count = 1, .body = ocw_slice_str("reply"), .author_name = ocw_slice_str("Ops Bot"),
                                .author_icon = ocw_slice_str("https://img.example/i.png") };
        ROUNDTRIP(ocw_encode_thread_reply(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_THREAD_REPLY, h, p);
        ocw_thread_reply out;
        CHECK(ocw_decode_thread_reply(&p, &out) == OCW_OK && slice_eq_str(out.author_name, "Ops Bot") &&
              slice_eq_str(out.author_icon, "https://img.example/i.png") && slice_eq_str(out.body, "reply") && out.parent_id == 9);
    }
    {
        ocw_ephemeral in = { 99, 7, 13, 5, 0, ocw_slice_str("only you"), ocw_slice_str(""), ocw_slice_str("Ops Bot"), ocw_slice_str(":fire:") };
        ROUNDTRIP(ocw_encode_ephemeral(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EPHEMERAL, h, p);
        ocw_ephemeral out;
        CHECK(ocw_decode_ephemeral(&p, &out) == OCW_OK && slice_eq_str(out.author_name, "Ops Bot") &&
              slice_eq_str(out.author_icon, ":fire:") && slice_eq_str(out.body, "only you"));
    }
    {   /* An icon past the cap: refused by the decoder. */
        static uint8_t big[OCW_AUTHOR_ICON_MAX + 1];
        memset(big, 'a', sizeof big);
        ocw_ephemeral in = { 1, 1, 1, 1, 0, ocw_slice_str("x"), ocw_slice_str(""), ocw_slice_str(""), { big, sizeof big } };
        ROUNDTRIP(ocw_encode_ephemeral(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EPHEMERAL, h, p);
        ocw_ephemeral out;
        CHECK(ocw_decode_ephemeral(&p, &out) == OCW_E_MALFORMED);
    }
}

static void test_outgoing_webhook_frames(void) {
    static uint8_t frame[4096];
    {
        ocw_create_outgoing_webhook in;
        memset(&in, 0, sizeof in);
        in.url = ocw_slice_str("https://ci.example/hook");
        in.events = ocw_slice_str("message reaction_added");
        in.n_channels = 2; in.channels[0] = 7; in.channels[1] = 9;
        ROUNDTRIP(ocw_encode_create_outgoing_webhook(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CREATE_OUTGOING_WEBHOOK, h, p);
        ocw_create_outgoing_webhook out;
        CHECK(ocw_decode_create_outgoing_webhook(&p, &out) == OCW_OK && out.url.len == 23 && out.events.len == 22 &&
              out.n_channels == 2 && out.channels[0] == 7 && out.channels[1] == 9);
    }
    {
        ocw_outgoing_webhook_secret in = { 4, ocw_slice_str("s3cr3t") };
        ROUNDTRIP(ocw_encode_outgoing_webhook_secret(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_OUTGOING_WEBHOOK_SECRET, h, p);
        ocw_outgoing_webhook_secret out;
        CHECK(ocw_decode_outgoing_webhook_secret(&p, &out) == OCW_OK && out.webhook_id == 4 && out.secret.len == 6);
    }
    {
        ROUNDTRIP(ocw_encode_list_outgoing_webhooks(&w, OCW_PROTOCOL_VERSION), OCW_MSG_LIST_OUTGOING_WEBHOOKS, h, p);
        CHECK(p.len == 0);
    }
    {
        static ocw_outgoing_webhook_entry e[2];
        memset(e, 0, sizeof e);
        e[0].webhook_id = 4; e[0].url = ocw_slice_str("https://a.example"); e[0].events = ocw_slice_str("message");
        e[0].enabled = 1; e[0].disabled_reason = ocw_slice_str(""); e[0].created_by = 3; e[0].created_at_ms = 100;
        e[0].n_channels = 1; e[0].channels[0] = 7;
        e[1].webhook_id = 5; e[1].url = ocw_slice_str("https://b.example"); e[1].events = ocw_slice_str("user_change");
        e[1].disabled_reason = ocw_slice_str("failing for 24 hours");
        ocw_outgoing_webhook_list in = { 2, e };
        ROUNDTRIP(ocw_encode_outgoing_webhook_list(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_OUTGOING_WEBHOOK_LIST, h, p);
        static ocw_outgoing_webhook_entry out[1];
        uint16_t n = 0;
        CHECK(ocw_decode_outgoing_webhook_list(&p, out, 1, &n) == OCW_OK && n == 2);   /* past the cap: read, dropped */
        CHECK(out[0].webhook_id == 4 && out[0].enabled == 1 && out[0].n_channels == 1 && out[0].channels[0] == 7 &&
              out[0].created_by == 3 && out[0].created_at_ms == 100);
    }
    {
        ocw_set_outgoing_webhook in = { 4, 0 };
        ROUNDTRIP(ocw_encode_set_outgoing_webhook(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_OUTGOING_WEBHOOK, h, p);
        ocw_set_outgoing_webhook out;
        CHECK(ocw_decode_set_outgoing_webhook(&p, &out) == OCW_OK && out.webhook_id == 4 && out.enabled == 0);
    }
    {
        ocw_delete_outgoing_webhook in = { 4 };
        ROUNDTRIP(ocw_encode_delete_outgoing_webhook(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DELETE_OUTGOING_WEBHOOK, h, p);
        ocw_delete_outgoing_webhook out;
        CHECK(ocw_decode_delete_outgoing_webhook(&p, &out) == OCW_OK && out.webhook_id == 4);
    }
    {
        /* 33 channels in a create's payload: more than a webhook takes. */
        uint8_t raw[1024]; ocw_wbuf w2; ocw_wbuf_init(&w2, raw, sizeof raw);
        ocw_w_str(&w2, ocw_slice_str("https://x"));
        ocw_w_str(&w2, ocw_slice_str("message"));
        ocw_w_u16(&w2, OCW_OUTWH_MAX_CHANNELS + 1);
        for (int k = 0; k <= OCW_OUTWH_MAX_CHANNELS; k++) ocw_w_u64(&w2, (uint64_t)k + 1);
        ocw_rbuf p2; ocw_rbuf_init(&p2, raw, w2.len);
        ocw_create_outgoing_webhook out;
        CHECK(ocw_decode_create_outgoing_webhook(&p2, &out) == OCW_E_MALFORMED);
    }
}

static void test_tts_frames(void) {
    uint8_t frame[4096];
    {
        ocw_tts_info in;
        memset(&in, 0, sizeof in);
        in.model_version = ocw_slice_str("voice-1/ttskit-1/rate-1.2");
        /* Three voices, with language tags of DIFFERENT lengths: the language
         * sits inside the repeated voice list, so a field appended in the wrong
         * place, or read as a fixed width, round-trips the first voice and
         * mis-aligns every one after it. One voice could not tell the
         * difference; these can. */
        in.count = 3;
        in.voices[0].id = ocw_slice_str("expr-voice-2-m");
        in.voices[0].label = ocw_slice_str("Jasper");
        in.voices[0].lang = ocw_slice_str("en-US");
        in.voices[1].id = ocw_slice_str("expr-voice-5-f");
        in.voices[1].label = ocw_slice_str("Kiki");
        in.voices[1].lang = ocw_slice_str("zh-Hant-HK");
        in.voices[2].id = ocw_slice_str("expr-voice-3-m");
        in.voices[2].label = ocw_slice_str("Bruno");
        in.voices[2].lang = ocw_slice_str("de");
        in.preview = ocw_slice_str("This is how I read your messages.");
        ROUNDTRIP(ocw_encode_tts_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_TTS_INFO, h, p);
        ocw_tts_info out;
        CHECK(ocw_decode_tts_info(&p, &out) == OCW_OK);
        CHECK(out.count == 3);
        CHECK(slice_eq_str(out.model_version, "voice-1/ttskit-1/rate-1.2"));
        CHECK(slice_eq_str(out.voices[0].lang, "en-US"));
        CHECK(slice_eq_str(out.voices[1].id, "expr-voice-5-f"));
        CHECK(slice_eq_str(out.voices[1].label, "Kiki"));
        CHECK(slice_eq_str(out.voices[1].lang, "zh-Hant-HK"));
        CHECK(slice_eq_str(out.voices[2].id, "expr-voice-3-m"));
        CHECK(slice_eq_str(out.voices[2].lang, "de"));
        CHECK(slice_eq_str(out.preview, "This is how I read your messages."));
    }
    {
        /* A daemon without read-aloud says so with no voices at all. */
        ocw_tts_info in;
        memset(&in, 0, sizeof in);
        in.model_version = ocw_slice_str("");
        in.preview = ocw_slice_str("");
        ROUNDTRIP(ocw_encode_tts_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_TTS_INFO, h, p);
        ocw_tts_info out;
        CHECK(ocw_decode_tts_info(&p, &out) == OCW_OK && out.count == 0);
    }
    {
        /* More voices than the frame holds is refused rather than read as a
         * mis-aligned rest of the payload: the count is a bound, not a hint. */
        uint8_t payload[] = { 0, 1,                          /* min_ver, max_ver */
                              0, 1, 'v',                     /* model_version */
                              OCW_TTS_VOICE_MAX + 1 };        /* impossible voice count */
        ocw_rbuf pr;
        ocw_rbuf_init(&pr, payload, sizeof payload);
        ocw_tts_info out;
        CHECK(ocw_decode_tts_info(&pr, &out) != OCW_OK);
    }
    {
        /* CAPABILITIES: names round-trip in order, including one a client does
         * not know, and none at all is a valid answer. */
        ocw_capabilities in;
        memset(&in, 0, sizeof in);
        in.count = 3;
        in.names[0] = ocw_slice_str(OCW_CAP_TTS);
        in.names[1] = ocw_slice_str("something-new");
        in.names[2] = ocw_slice_str(OCW_CAP_STT);
        ROUNDTRIP(ocw_encode_capabilities(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CAPABILITIES, h, p);
        ocw_capabilities out;
        CHECK(ocw_decode_capabilities(&p, &out) == OCW_OK && out.count == 3);
        CHECK(slice_eq_str(out.names[0], "tts"));
        CHECK(slice_eq_str(out.names[1], "something-new"));
        CHECK(slice_eq_str(out.names[2], "stt"));
    }
    {
        ocw_capabilities in;
        memset(&in, 0, sizeof in);
        ROUNDTRIP(ocw_encode_capabilities(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CAPABILITIES, h, p);
        ocw_capabilities out;
        CHECK(ocw_decode_capabilities(&p, &out) == OCW_OK && out.count == 0);
    }
    {   /* The workspace's settings, read-only: keys and values, in order. */
        ocw_workspace_settings in;
        memset(&in, 0, sizeof in);
        in.count = 2;
        in.keys[0] = ocw_slice_str("workspace_name");   in.values[0] = ocw_slice_str("Acme");
        in.keys[1] = ocw_slice_str("default_channels"); in.values[1] = ocw_slice_str("");
        ROUNDTRIP(ocw_encode_workspace_settings(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_WORKSPACE_SETTINGS, h, p);
        ocw_workspace_settings out;
        CHECK(ocw_decode_workspace_settings(&p, &out) == OCW_OK && out.count == 2);
        CHECK(slice_eq_str(out.keys[0], "workspace_name") && slice_eq_str(out.values[0], "Acme"));
        CHECK(slice_eq_str(out.keys[1], "default_channels") && out.values[1].len == 0);
    }
    {   /* More settings than the frame holds is refused. */
        uint8_t payload[] = { OCW_WS_SETTINGS_MAX + 1 };
        ocw_rbuf pr;
        ocw_rbuf_init(&pr, payload, sizeof payload);
        ocw_workspace_settings out;
        CHECK(ocw_decode_workspace_settings(&pr, &out) != OCW_OK);
    }
    {
        /* More names than the frame holds is refused, as TTS_INFO's voices are. */
        uint8_t payload[] = { OCW_CAP_MAX + 1 };
        ocw_rbuf pr;
        ocw_rbuf_init(&pr, payload, sizeof payload);
        ocw_capabilities out;
        CHECK(ocw_decode_capabilities(&pr, &out) != OCW_OK);
    }
    {
        ocw_voice_preview_get in = { ocw_slice_str("expr-voice-5-f"), 77 };
        ROUNDTRIP(ocw_encode_voice_preview_get(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_VOICE_PREVIEW_GET, h, p);
        ocw_voice_preview_get out;
        CHECK(ocw_decode_voice_preview_get(&p, &out) == OCW_OK && slice_eq_str(out.voice_id, "expr-voice-5-f") && out.user_id == 77);
    }
    {
        ocw_stt_info in = { ocw_slice_str("en-US/recognizer/1"), ocw_slice_str("en-US"), 30000 };
        ROUNDTRIP(ocw_encode_stt_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_STT_INFO, h, p);
        ocw_stt_info out;
        CHECK(ocw_decode_stt_info(&p, &out) == OCW_OK);
        CHECK(slice_eq_str(out.model_version, "en-US/recognizer/1"));
        CHECK(slice_eq_str(out.lang, "en-US") && out.max_segment_ms == 30000);
    }
    {
        ocw_stt_begin in = { 7, OCW_STT_MODE_FREE, 42, 900, {0}, 480000 };
        for (int i = 0; i < 16; i++) in.idem[i] = (uint8_t)(0xA0 + i);
        ROUNDTRIP(ocw_encode_stt_begin(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_STT_BEGIN, h, p);
        ocw_stt_begin out;
        CHECK(ocw_decode_stt_begin(&p, &out) == OCW_OK);
        CHECK(out.segment_id == 7 && out.mode == OCW_STT_MODE_FREE && out.channel_id == 42);
        CHECK(out.thread_root == 900 && out.sample_count == 480000);
        CHECK(!memcmp(out.idem, in.idem, 16));
    }
    {
        uint8_t pcm[6] = { 1, 2, 3, 4, 5, 6 };
        ocw_stt_chunk in = { 7, 3, { pcm, sizeof pcm } };
        ROUNDTRIP(ocw_encode_stt_chunk(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_STT_CHUNK, h, p);
        ocw_stt_chunk out;
        CHECK(ocw_decode_stt_chunk(&p, &out) == OCW_OK);
        CHECK(out.segment_id == 7 && out.seq == 3 && out.data.len == 6 && !memcmp(out.data.ptr, pcm, 6));
    }
    {
        ocw_stt_end in = { 7 };
        ROUNDTRIP(ocw_encode_stt_end(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_STT_END, h, p);
        ocw_stt_end out;
        CHECK(ocw_decode_stt_end(&p, &out) == OCW_OK && out.segment_id == 7);
    }
    {
        ocw_stt_text in = { 7, 555, ocw_slice_str("Send the report to @dana.") };
        ROUNDTRIP(ocw_encode_stt_text(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_STT_TEXT, h, p);
        ocw_stt_text out;
        CHECK(ocw_decode_stt_text(&p, &out) == OCW_OK);
        CHECK(out.segment_id == 7 && out.message_id == 555 && slice_eq_str(out.text, "Send the report to @dana."));
    }
    {
        ocw_audio_get in = { 4242 };
        ROUNDTRIP(ocw_encode_audio_get(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUDIO_GET, h, p);
        ocw_audio_get out;
        CHECK(ocw_decode_audio_get(&p, &out) == OCW_OK && out.message_id == 4242);
    }
    {
        ocw_audio_info in = { 4242, 5533, 18836 };
        ROUNDTRIP(ocw_encode_audio_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUDIO_INFO, h, p);
        ocw_audio_info out;
        CHECK(ocw_decode_audio_info(&p, &out) == OCW_OK);
        CHECK(out.message_id == 4242 && out.duration_ms == 5533 && out.total_size == 18836);
    }
    {
        uint8_t audio[300];
        for (size_t i = 0; i < sizeof audio; i++) audio[i] = (uint8_t)(i * 7);
        ocw_audio_chunk in = { 4242, 3, { audio, sizeof audio } };
        ROUNDTRIP(ocw_encode_audio_chunk(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUDIO_CHUNK, h, p);
        ocw_audio_chunk out;
        CHECK(ocw_decode_audio_chunk(&p, &out) == OCW_OK);
        CHECK(out.message_id == 4242 && out.seq == 3 && out.data.len == sizeof audio);
        CHECK(out.data.ptr && memcmp(out.data.ptr, audio, sizeof audio) == 0);
    }
    {
        ocw_audio_end in = { 4242 };
        ROUNDTRIP(ocw_encode_audio_end(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_AUDIO_END, h, p);
        ocw_audio_end out;
        CHECK(ocw_decode_audio_end(&p, &out) == OCW_OK && out.message_id == 4242);
    }
    /* The export of a video message (ARCH-135): the download's shape, by attachment. */
    {
        ocw_export_get in = { 0x1122334455667788ull };
        ROUNDTRIP(ocw_encode_export_get(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EXPORT_GET, h, p);
        ocw_export_get out;
        CHECK(ocw_decode_export_get(&p, &out) == OCW_OK && out.attachment_id == 0x1122334455667788ull);
    }
    {
        ocw_export_info in = { 71, 10033, 21638581 };
        ROUNDTRIP(ocw_encode_export_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EXPORT_INFO, h, p);
        ocw_export_info out;
        CHECK(ocw_decode_export_info(&p, &out) == OCW_OK);
        CHECK(out.attachment_id == 71 && out.duration_ms == 10033 && out.total_size == 21638581);
    }
    {
        uint8_t data[300];
        for (size_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 11);
        ocw_export_chunk in = { 71, 9, { data, sizeof data } };
        ROUNDTRIP(ocw_encode_export_chunk(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EXPORT_CHUNK, h, p);
        ocw_export_chunk out;
        CHECK(ocw_decode_export_chunk(&p, &out) == OCW_OK);
        CHECK(out.attachment_id == 71 && out.seq == 9 && out.data.len == sizeof data);
        CHECK(out.data.ptr && memcmp(out.data.ptr, data, sizeof data) == 0);
    }
    {
        ocw_export_end in = { 71 };
        ROUNDTRIP(ocw_encode_export_end(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EXPORT_END, h, p);
        ocw_export_end out;
        CHECK(ocw_decode_export_end(&p, &out) == OCW_OK && out.attachment_id == 71);
    }
    /* Malformed: an EXPORT_GET a byte short is refused, not guessed at. */
    {
        ocw_export_get in = { 71 };
        ROUNDTRIP(ocw_encode_export_get(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EXPORT_GET, h, p);
        p.len -= 1;
        ocw_export_get out;
        CHECK(ocw_decode_export_get(&p, &out) != OCW_OK);
    }
    CHECK(ocw_error_text(OCW_ERR_EXPORT_UNAVAILABLE) != NULL);
}

/* Blocks and DM privacy. */
static void test_block_frames(void) {
    {
        ocw_set_block in = { 77, 1 };
        ROUNDTRIP(ocw_encode_set_block(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_BLOCK, h, p);
        ocw_set_block out;
        CHECK(ocw_decode_set_block(&p, &out) == OCW_OK);
        CHECK(out.blocked_id == 77 && out.on == 1);
    }
    {
        uint64_t ids[3] = { 5, 9, 12 };
        ocw_blocks in = { OCW_DM_PRIVACY_NOBODY, 3, ids };
        ROUNDTRIP(ocw_encode_blocks(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BLOCKS, h, p);
        uint64_t out[OCW_MAX_BLOCKS]; uint8_t priv = 0; uint16_t n = 0;
        CHECK(ocw_decode_blocks(&p, &priv, out, &n) == OCW_OK);
        CHECK(priv == OCW_DM_PRIVACY_NOBODY && n == 3 && out[0] == 5 && out[2] == 12);
    }
    {
        ocw_blocks in = { OCW_DM_PRIVACY_ANYONE, 0, NULL };   /* nobody blocked */
        ROUNDTRIP(ocw_encode_blocks(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BLOCKS, h, p);
        uint64_t out[OCW_MAX_BLOCKS]; uint8_t priv = 9; uint16_t n = 9;
        CHECK(ocw_decode_blocks(&p, &priv, out, &n) == OCW_OK);
        CHECK(priv == OCW_DM_PRIVACY_ANYONE && n == 0);
    }
    {
        /* More than the limit is refused both ways. */
        ocw_blocks in = { 0, OCW_MAX_BLOCKS + 1, NULL };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_blocks(&w, OCW_PROTOCOL_VERSION, &in) == OCW_E_OVERFLOW);
        uint8_t bad[3] = { 0, 0, 0 };
        ocw_wbuf bw; ocw_wbuf_init(&bw, bad, sizeof bad);
        ocw_w_u8(&bw, 0); ocw_w_u16(&bw, OCW_MAX_BLOCKS + 1);
        ocw_rbuf br; ocw_rbuf_init(&br, bad, sizeof bad);
        uint64_t out[OCW_MAX_BLOCKS]; uint8_t priv = 0; uint16_t n = 0;
        CHECK(ocw_decode_blocks(&br, &priv, out, &n) == OCW_E_MALFORMED);
    }
    {
        ROUNDTRIP(ocw_encode_list_blocks(&w, OCW_PROTOCOL_VERSION), OCW_MSG_LIST_BLOCKS, h, p);
        CHECK(p.len == 0);
    }
    {
        ocw_block_entry ents[2] = { { 1, 2, 1700000000000ull }, { 3, 4, 5 } };
        ocw_block_list in = { 2, ents };
        ROUNDTRIP(ocw_encode_block_list(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_BLOCK_LIST, h, p);
        static ocw_block_entry out[OCW_BLOCK_LIST_MAX]; uint16_t n = 0;
        CHECK(ocw_decode_block_list(&p, out, &n) == OCW_OK);
        CHECK(n == 2 && out[0].blocker_id == 1 && out[0].blocked_id == 2 && out[0].since_ms == 1700000000000ull);
        CHECK(out[1].blocker_id == 3 && out[1].since_ms == 5);
    }
    {
        ocw_block_list in = { OCW_BLOCK_LIST_MAX + 1, NULL };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_block_list(&w, OCW_PROTOCOL_VERSION, &in) == OCW_E_OVERFLOW);
    }
    {
        ROUNDTRIP(ocw_encode_set_dm_privacy(&w, OCW_PROTOCOL_VERSION, OCW_DM_PRIVACY_NOBODY), OCW_MSG_SET_DM_PRIVACY, h, p);
        uint8_t v = 0;
        CHECK(ocw_decode_set_dm_privacy(&p, &v) == OCW_OK && v == OCW_DM_PRIVACY_NOBODY);
    }
    /* The refusal says nothing about why. */
    {
        const char *t = ocw_error_text(OCW_ERR_DM_REFUSED);
        CHECK(t && strstr(t, "block") == NULL && strstr(t, "privacy") == NULL);
    }
}

/* A workspace's own profile fields, and the values PROFILE_INFO carries. */
/* An edited message's earlier versions (REQ-051), both ways; more than the
 * most is refused. */
static void test_message_version_frames(void) {
    {
        ocw_get_message_versions in = { 7, 42 }, out = { 0, 0 };
        ROUNDTRIP(ocw_encode_get_message_versions(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_GET_MESSAGE_VERSIONS, h, p);
        CHECK(ocw_decode_get_message_versions(&p, &out) == OCW_OK && out.channel_id == 7 && out.message_id == 42);
    }
    {
        ocw_message_version v[2] = { { 3000, ocw_slice_str("at two") }, { 2000, ocw_slice_str("at one") } };
        ocw_message_versions in = { 7, 42, 2, v };
        ROUNDTRIP(ocw_encode_message_versions(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_MESSAGE_VERSIONS, h, p);
        ocw_message_version ov[OCW_MAX_MESSAGE_VERSIONS];
        ocw_message_versions out;
        CHECK(ocw_decode_message_versions(&p, &out, ov, OCW_MAX_MESSAGE_VERSIONS) == OCW_OK);
        CHECK(out.count == 2 && out.message_id == 42 && ov[0].replaced_at == 3000 && slice_eq_str(ov[1].body, "at one"));
    }
    {
        ocw_message_versions too = { 7, 42, OCW_MAX_MESSAGE_VERSIONS + 1, NULL };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_message_versions(&w, OCW_PROTOCOL_VERSION, &too) == OCW_E_OVERFLOW);
    }
}

/* Reminders (REQ-283), both ways; more than the most is refused. */
static void test_reminder_frames(void) {
    {
        ocw_set_reminder in = { 4, OCW_REMINDER_SET, 0, 7, 99, 1767225600000ull, OCW_REPEAT_WEEKDAYS, ocw_slice_str("standup") };
        ROUNDTRIP(ocw_encode_set_reminder(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_REMINDER, h, p);
        ocw_set_reminder out;
        CHECK(ocw_decode_set_reminder(&p, &out) == OCW_OK && out.reminder_id == 4 && out.target_channel_id == 7 &&
              out.message_id == 99 && out.at_ms == 1767225600000ull && out.repeat == OCW_REPEAT_WEEKDAYS &&
              slice_eq_str(out.text, "standup"));
    }
    {
        ocw_reminder_entry e[2] = { { 1, 3, 0, 0, 5000, OCW_REPEAT_NONE, ocw_slice_str("call") },
                                   { 2, 0, 7, 0, 6000, OCW_REPEAT_MONTHLY, ocw_slice_str("invoices") } };
        ocw_reminders in = { 2, e };
        ROUNDTRIP(ocw_encode_reminders(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_REMINDERS, h, p);
        ocw_reminder_entry out[OCW_MAX_REMINDERS]; uint16_t n = 0;
        CHECK(ocw_decode_reminders(&p, out, OCW_MAX_REMINDERS, &n) == OCW_OK && n == 2 && out[1].target_channel_id == 7 &&
              out[1].repeat == OCW_REPEAT_MONTHLY && slice_eq_str(out[0].text, "call"));
    }
    {
        ocw_reminders too = { OCW_MAX_REMINDERS + 1, NULL };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_reminders(&w, OCW_PROTOCOL_VERSION, &too) == OCW_E_OVERFLOW);
    }
}

/* SUMMARIZE (REQ-310) both ways, a thread's root after the span. */
static void test_summarize_frames(void) {
    ocw_summarize in = { 7, 3, OCW_SUM_THREAD, 0, 0, 4242, 0 }, out;
    ROUNDTRIP(ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SUMMARIZE, h, p);
    CHECK(ocw_decode_summarize(&p, &out) == OCW_OK && out.req_id == 7 && out.channel_id == 3 &&
          out.scope == OCW_SUM_THREAD && out.thread_root == 4242);
}

/* Recently deleted files (REQ-052), both ways. */
static void test_deleted_file_frames(void) {
    {
        ROUNDTRIP(ocw_encode_list_deleted_files(&w, OCW_PROTOCOL_VERSION), OCW_MSG_LIST_DELETED_FILES, h, p);
        CHECK(ocw_decode_list_deleted_files(&p) == OCW_OK);
    }
    {
        ocw_deleted_file f[1] = { { 921, 1, ocw_slice_str("plan.pdf"), 2048, 5000, 3, 4 } };
        ocw_deleted_files in = { 1, f };
        ROUNDTRIP(ocw_encode_deleted_files(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_DELETED_FILES, h, p);
        ocw_deleted_file out[OCW_MAX_DELETED_FILES]; uint16_t n = 0;
        CHECK(ocw_decode_deleted_files(&p, out, OCW_MAX_DELETED_FILES, &n) == OCW_OK && n == 1 &&
              out[0].attachment_id == 921 && slice_eq_str(out[0].filename, "plan.pdf") && out[0].size == 2048 &&
              out[0].deleted_by == 3 && out[0].uploader_id == 4);
    }
    {
        ocw_restore_file in = { 921 }, out = { 0 };
        ROUNDTRIP(ocw_encode_restore_file(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_RESTORE_FILE, h, p);
        CHECK(ocw_decode_restore_file(&p, &out) == OCW_OK && out.attachment_id == 921);
    }
}

/* Workspace linkifiers (MARKDOWN.md §4), both ways. */
static void test_linkifier_frames(void) {
    {
        ocw_set_linkifier in = { 5, 0, 2, ocw_slice_str("ENG-(\\d+)"), ocw_slice_str("https://t.example/{1}") }, out;
        ROUNDTRIP(ocw_encode_set_linkifier(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_LINKIFIER, h, p);
        CHECK(ocw_decode_set_linkifier(&p, &out) == OCW_OK && out.linkifier_id == 5 && out.position == 2 &&
              slice_eq_str(out.pattern, "ENG-(\\d+)") && slice_eq_str(out.address, "https://t.example/{1}"));
    }
    {
        ocw_linkifier_entry e[1] = { { 5, 2, ocw_slice_str("ENG-(\\d+)"), ocw_slice_str("https://t.example/{1}") } };
        ocw_linkifiers in = { 1, e };
        ROUNDTRIP(ocw_encode_linkifiers(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_LINKIFIERS, h, p);
        ocw_linkifier_entry out[OCW_MAX_LINKIFIERS]; uint16_t n = 0;
        CHECK(ocw_decode_linkifiers(&p, out, OCW_MAX_LINKIFIERS, &n) == OCW_OK && n == 1 && out[0].linkifier_id == 5 &&
              slice_eq_str(out[0].address, "https://t.example/{1}"));
    }
}

static void test_profile_field_frames(void) {
    {
        ocw_set_profile_field in = { 9, OCW_PROFILE_FIELD_SET, OCW_PROFILE_FIELD_LINK, 3, ocw_slice_str("Homepage"), ocw_slice_str("Work") };
        ROUNDTRIP(ocw_encode_set_profile_field(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_PROFILE_FIELD, h, p);
        ocw_set_profile_field out;
        CHECK(ocw_decode_set_profile_field(&p, &out) == OCW_OK);
        CHECK(out.field_id == 9 && out.op == OCW_PROFILE_FIELD_SET && out.kind == OCW_PROFILE_FIELD_LINK &&
              out.position == 3 && slice_eq_str(out.label, "Homepage") && slice_eq_str(out.section, "Work"));
    }
    {
        ocw_profile_field fs[2] = { { 1, OCW_PROFILE_FIELD_DATE, 1, ocw_slice_str("Start date"), ocw_slice_str("Work") },
                                   { 2, OCW_PROFILE_FIELD_PERSON, 2, ocw_slice_str("Manager"), ocw_slice_str("") } };
        ocw_profile_fields in = { 2, fs };
        ROUNDTRIP(ocw_encode_profile_fields(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PROFILE_FIELDS, h, p);
        ocw_profile_field out[OCW_MAX_PROFILE_FIELDS]; uint8_t n = 0;
        CHECK(ocw_decode_profile_fields(&p, out, &n) == OCW_OK);
        CHECK(n == 2 && out[0].field_id == 1 && slice_eq_str(out[0].label, "Start date") && slice_eq_str(out[0].section, "Work"));
        CHECK(out[0].kind == OCW_PROFILE_FIELD_DATE && out[1].kind == OCW_PROFILE_FIELD_PERSON && out[1].position == 2 &&
              out[1].section.len == 0);
    }
    {
        /* More than twenty is refused both ways. */
        ocw_profile_fields in = { OCW_MAX_PROFILE_FIELDS + 1, NULL };
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_profile_fields(&w, OCW_PROTOCOL_VERSION, &in) == OCW_E_OVERFLOW);
        uint8_t bad[1] = { OCW_MAX_PROFILE_FIELDS + 1 };
        ocw_rbuf br; ocw_rbuf_init(&br, bad, sizeof bad);
        ocw_profile_field out[OCW_MAX_PROFILE_FIELDS]; uint8_t n = 0;
        CHECK(ocw_decode_profile_fields(&br, out, &n) == OCW_E_MALFORMED);
    }
    {
        ocw_profile_field_value in = { 4, ocw_slice_str("Platform") };
        ROUNDTRIP(ocw_encode_set_profile_field_value(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_PROFILE_FIELD_VALUE, h, p);
        ocw_profile_field_value out;
        CHECK(ocw_decode_set_profile_field_value(&p, &out) == OCW_OK);
        CHECK(out.field_id == 4 && slice_eq_str(out.value, "Platform"));
    }
    {
        /* PROFILE_INFO's values ride after the voice, as of protocol 40. */
        static ocw_profile_info in;
        memset(&in, 0, sizeof in);
        in.user_id = 7; in.display_name = ocw_slice_str("bob"); in.voice_id = ocw_slice_str("v1");
        in.n_fields = 2;
        in.fields[0] = (ocw_profile_field_value){ 2, ocw_slice_str("https://example.com") };
        in.fields[1] = (ocw_profile_field_value){ 1, ocw_slice_str("Platform") };
        ROUNDTRIP(ocw_encode_profile_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_PROFILE_INFO, h, p);
        static ocw_profile_info out;
        CHECK(ocw_decode_profile_info(&p, &out) == OCW_OK);
        CHECK(out.user_id == 7 && slice_eq_str(out.voice_id, "v1") && out.n_fields == 2);
        CHECK(out.fields[0].field_id == 2 && slice_eq_str(out.fields[0].value, "https://example.com"));
        CHECK(out.fields[1].field_id == 1 && slice_eq_str(out.fields[1].value, "Platform"));
    }
    {
        static ocw_profile_info in;
        memset(&in, 0, sizeof in);
        in.n_fields = OCW_MAX_PROFILE_FIELDS + 1;
        ocw_wbuf w; ocw_wbuf_init(&w, frame, sizeof frame);
        CHECK(ocw_encode_profile_info(&w, OCW_PROTOCOL_VERSION, &in) == OCW_E_OVERFLOW);
    }
}

/* Out of office (REQ-122). */
static void test_out_of_office_frames(void) {
    {
        ocw_set_out_of_office in = { 1000, 2000, ocw_slice_str("Back on the 3rd") };
        ROUNDTRIP(ocw_encode_set_out_of_office(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_OUT_OF_OFFICE, h, p);
        ocw_set_out_of_office out;
        CHECK(ocw_decode_set_out_of_office(&p, &out) == OCW_OK);
        CHECK(out.start_ms == 1000 && out.end_ms == 2000 && slice_eq_str(out.message, "Back on the 3rd"));
    }
    {
        ocw_set_out_of_office in = { 0, 0, ocw_slice_str("") };   /* the clear */
        ROUNDTRIP(ocw_encode_set_out_of_office(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SET_OUT_OF_OFFICE, h, p);
        ocw_set_out_of_office out;
        CHECK(ocw_decode_set_out_of_office(&p, &out) == OCW_OK && out.end_ms == 0 && out.message.len == 0);
    }
}

/* A channel's managers (REQ-036b): the two frames, and CHANNEL_INFO naming the
 * creator and managers after its encrypted-DM byte. */
static void test_channel_manager_frames(void) {
    {
        ocw_channel_member_op in = { 7, 42 };
        ROUNDTRIP(ocw_encode_channel_add_manager(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CHANNEL_ADD_MANAGER, h, p);
        ocw_channel_member_op out;
        CHECK(ocw_decode_channel_manager_op(&p, &out) == OCW_OK && out.channel_id == 7 && out.user_id == 42);
    }
    {
        ocw_channel_member_op in = { 7, 43 };
        ROUNDTRIP(ocw_encode_channel_remove_manager(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CHANNEL_REMOVE_MANAGER, h, p);
        ocw_channel_member_op out;
        CHECK(ocw_decode_channel_manager_op(&p, &out) == OCW_OK && out.channel_id == 7 && out.user_id == 43);
    }
    {
        static ocw_channel_info in;
        memset(&in, 0, sizeof in);
        in.channel_id = 9; in.name = ocw_slice_str("crew"); in.topic = ocw_slice_str("");
        in.creator_id = 5; in.n_managers = 2; in.managers[0] = 5; in.managers[1] = 11;
        in.call_policy = OCW_CALLS_MANAGERS;
        in.hidden_tabs = OCW_TAB_FILES | OCW_TAB_PINS;
        ROUNDTRIP(ocw_encode_channel_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CHANNEL_INFO, h, p);
        static ocw_channel_info out;
        CHECK(ocw_decode_channel_info(&p, &out) == OCW_OK && out.hidden_tabs == (OCW_TAB_FILES | OCW_TAB_PINS));
        CHECK(out.channel_id == 9 && out.creator_id == 5 && out.n_managers == 2 &&
              out.managers[0] == 5 && out.managers[1] == 11 && out.call_policy == OCW_CALLS_MANAGERS);
    }
    {
        /* None, and unknown: zero and zero. */
        static ocw_channel_info in;
        memset(&in, 0, sizeof in);
        in.channel_id = 1; in.name = ocw_slice_str("general"); in.topic = ocw_slice_str("");
        ROUNDTRIP(ocw_encode_channel_info(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_CHANNEL_INFO, h, p);
        static ocw_channel_info out;
        CHECK(ocw_decode_channel_info(&p, &out) == OCW_OK && out.creator_id == 0 && out.n_managers == 0);
    }
}

/* A custom emoji's rename, and the catalogue carrying when each was added and
 * its old names (REQ-072). */
static void test_emoji_rename_frames(void) {
    {
        ocw_rename_emoji in = { ocw_slice_str("shipit"), ocw_slice_str("launch") };
        ROUNDTRIP(ocw_encode_rename_emoji(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_RENAME_EMOJI, h, p);
        ocw_rename_emoji out;
        CHECK(ocw_decode_rename_emoji(&p, &out) == OCW_OK);
        CHECK(slice_eq_str(out.name, "shipit") && slice_eq_str(out.new_name, "launch"));
    }
    {
        static ocw_emoji_entry ents[2];
        memset(ents, 0, sizeof ents);
        ents[0].name = ocw_slice_str("launch"); ents[0].attachment_id = 11; ents[0].created_by = 2;
        ents[0].created_at = 1700000000000ull; ents[0].n_aliases = 2;
        ents[0].aliases[0] = ocw_slice_str("shipit"); ents[0].aliases[1] = ocw_slice_str("go");
        ents[1].name = ocw_slice_str("party"); ents[1].attachment_id = 12; ents[1].created_by = 3;
        ents[1].created_at = 5;
        ocw_emoji_list in = { 2, ents };
        ROUNDTRIP(ocw_encode_emoji_list(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EMOJI_LIST, h, p);
        static ocw_emoji_entry out[2]; uint16_t n = 0;
        CHECK(ocw_decode_emoji_list(&p, out, 2, &n) == OCW_OK && n == 2);
        CHECK(slice_eq_str(out[0].name, "launch") && out[0].created_at == 1700000000000ull && out[0].n_aliases == 2);
        CHECK(slice_eq_str(out[0].aliases[0], "shipit") && slice_eq_str(out[0].aliases[1], "go"));
        /* The entry after one with aliases reads back whole: the stride holds. */
        CHECK(slice_eq_str(out[1].name, "party") && out[1].attachment_id == 12 && out[1].created_at == 5 &&
              out[1].n_aliases == 0);
    }
}

/* Every reason code the protocol defines. */
static const struct { const char *name; int code; } REASON_CODES[] = {
    { "MALFORMED_FRAME",        OCW_ERR_MALFORMED_FRAME },
    { "VERSION_TOO_OLD",        OCW_ERR_VERSION_TOO_OLD },
    { "VERSION_TOO_NEW",        OCW_ERR_VERSION_TOO_NEW },
    { "UNEXPECTED_MSG_TYPE",    OCW_ERR_UNEXPECTED_MSG_TYPE },
    { "VERSION_MISMATCH",       OCW_ERR_VERSION_MISMATCH },
    { "FRAME_TOO_LARGE",        OCW_ERR_FRAME_TOO_LARGE },
    { "AUTH_INVALID_TOKEN",     OCW_ERR_AUTH_INVALID_TOKEN },
    { "AUTH_REQUIRED",          OCW_ERR_AUTH_REQUIRED },
    { "AUTH_RATE_LIMITED",      OCW_ERR_AUTH_RATE_LIMITED },
    { "USER_LIMIT",             OCW_ERR_USER_LIMIT },
    { "AUTH_NOT_ALLOWED",       OCW_ERR_AUTH_NOT_ALLOWED },
    { "AUTH_SOURCE_UNAVAILABLE", OCW_ERR_AUTH_SOURCE_UNAVAILABLE },
    { "UNKNOWN_CHANNEL",        OCW_ERR_UNKNOWN_CHANNEL },
    { "NOT_A_MEMBER",           OCW_ERR_NOT_A_MEMBER },
    { "BODY_TOO_LARGE",         OCW_ERR_BODY_TOO_LARGE },
    { "SEND_RATE_LIMITED",      OCW_ERR_SEND_RATE_LIMITED },
    { "FORBIDDEN",              OCW_ERR_FORBIDDEN },
    { "LAST_OWNER",             OCW_ERR_LAST_OWNER },
    { "UNKNOWN_MESSAGE",        OCW_ERR_UNKNOWN_MESSAGE },
    { "INVALID_CHANNEL",        OCW_ERR_INVALID_CHANNEL },
    { "INVALID_REACTION",       OCW_ERR_INVALID_REACTION },
    { "ATTACHMENT_TOO_LARGE",   OCW_ERR_ATTACHMENT_TOO_LARGE },
    { "UNKNOWN_ATTACHMENT",     OCW_ERR_UNKNOWN_ATTACHMENT },
    { "STORAGE_FULL",           OCW_ERR_STORAGE_FULL },
    { "ATTACHMENT_GONE",        OCW_ERR_ATTACHMENT_GONE },
    { "INVALID_DEVICE_TOKEN",   OCW_ERR_INVALID_DEVICE_TOKEN },
    { "TRANSFER_PROTOCOL",      OCW_ERR_TRANSFER_PROTOCOL },
    { "UNKNOWN_WEBHOOK",        OCW_ERR_UNKNOWN_WEBHOOK },
    { "CHANNEL_EXISTS",         OCW_ERR_CHANNEL_EXISTS },
    { "TOO_MANY_PINS",          OCW_ERR_TOO_MANY_PINS },
    { "CHANNEL_ARCHIVED",       OCW_ERR_CHANNEL_ARCHIVED },
    { "INVALID_MESSAGE",        OCW_ERR_INVALID_MESSAGE },
    { "DM_REFUSED",             OCW_ERR_DM_REFUSED },
    { "INVALID_PROFILE_FIELD",  OCW_ERR_INVALID_PROFILE_FIELD },
    { "INVALID_OUT_OF_OFFICE",  OCW_ERR_INVALID_OUT_OF_OFFICE },
    { "EMOJI_ALIAS_LIMIT",      OCW_ERR_EMOJI_ALIAS_LIMIT },
    { "INTERNAL",               OCW_ERR_INTERNAL },
    { "AUTH_PENDING",          OCW_ERR_AUTH_PENDING },
    { "AUTH_SLOW_DOWN",        OCW_ERR_AUTH_SLOW_DOWN },
    { "AUTH_EXPIRED",          OCW_ERR_AUTH_EXPIRED },
    { "AUTH_DENIED",           OCW_ERR_AUTH_DENIED },
    { "AUTH_USE_PROVIDER",     OCW_ERR_AUTH_USE_PROVIDER },
    { "AUTH_SETUP_REQUIRED",   OCW_ERR_AUTH_SETUP_REQUIRED },
    { "MEDIA_INVALID",         OCW_ERR_MEDIA_INVALID },
    { "MEDIA_TOO_LARGE",       OCW_ERR_MEDIA_TOO_LARGE },
    { "NOT_RENDERABLE",        OCW_ERR_NOT_RENDERABLE },
    { "TTS_UNAVAILABLE",       OCW_ERR_TTS_UNAVAILABLE },
    { "CALL_UNAVAILABLE",      OCW_ERR_CALL_UNAVAILABLE },
    { "SEGMENT_TOO_LONG",      OCW_ERR_SEGMENT_TOO_LONG },
    { "STT_UNAVAILABLE",       OCW_ERR_STT_UNAVAILABLE },
    { "CALL_FULL",             OCW_ERR_CALL_FULL },
    { "NOT_CALL_STARTER",      OCW_ERR_NOT_CALL_STARTER },
    { "NOT_IN_CALL",           OCW_ERR_NOT_IN_CALL },
    { "INVITE_UNREDEEMABLE",   OCW_ERR_INVITE_UNREDEEMABLE },
    { "GROUP_HANDLE_TAKEN",    OCW_ERR_GROUP_HANDLE_TAKEN },
    { "UNKNOWN_GROUP",         OCW_ERR_UNKNOWN_GROUP },
    { "MEMBER_VIA_GROUP",      OCW_ERR_MEMBER_VIA_GROUP },
    { "INVALID_GROUP",         OCW_ERR_INVALID_GROUP },
    { "SIGNUP_LIMITED",        OCW_ERR_SIGNUP_LIMITED },
    { "DEMO_LIMIT",            OCW_ERR_DEMO_LIMIT },
    { "INVALID_POLL",          OCW_ERR_INVALID_POLL },
    { "POLL_CLOSED",           OCW_ERR_POLL_CLOSED },
    { "POLL_HAS_VOTES",        OCW_ERR_POLL_HAS_VOTES },
    { "TODO_NO_EDIT",          OCW_ERR_TODO_NO_EDIT },
    { "TODO_INVALID",          OCW_ERR_TODO_INVALID },
    { "TODO_DUPLICATE",        OCW_ERR_TODO_DUPLICATE },
    { "TODO_FULL",             OCW_ERR_TODO_FULL },
    { "EDIT_WINDOW_CLOSED",    OCW_ERR_EDIT_WINDOW_CLOSED },
    { "WORKSPACE_SENDER",      OCW_ERR_WORKSPACE_SENDER },
    { "CANNOT_MOVE",           OCW_ERR_CANNOT_MOVE },
    { "EXPORT_UNAVAILABLE",    OCW_ERR_EXPORT_UNAVAILABLE },
    { "CALL_SUBJECT",          OCW_ERR_CALL_SUBJECT },
    { "RECORDING_UNAVAILABLE", OCW_ERR_RECORDING_UNAVAILABLE },
    { "PREVIEW_MISSING",       OCW_ERR_PREVIEW_MISSING },
    { "PREVIEW_RUNG",          OCW_ERR_PREVIEW_RUNG },
    { "UNKNOWN_SCOPE",         OCW_ERR_UNKNOWN_SCOPE },
    { "TOO_MANY_TOKENS",       OCW_ERR_TOO_MANY_TOKENS },
    { "UNKNOWN_CODE",          OCW_ERR_UNKNOWN_CODE },
    { "UNKNOWN_CONNECTION",    OCW_ERR_UNKNOWN_CONNECTION },
    { "BAD_LIFETIME",          OCW_ERR_BAD_LIFETIME },
    { "CONNECTIONS_OFF",       OCW_ERR_CONNECTIONS_OFF },
    { "WEBHOOK_URL",           OCW_ERR_WEBHOOK_URL },
    { "WEBHOOK_EVENT",         OCW_ERR_WEBHOOK_EVENT },
    { "WEBHOOK_UNVERIFIED",    OCW_ERR_WEBHOOK_UNVERIFIED },
    { "RELEASE_NOTES_UNAVAILABLE", OCW_ERR_RELEASE_NOTES_UNAVAILABLE },
};

static void test_reason_codes_unique(void) {
    static const size_t n = sizeof REASON_CODES / sizeof REASON_CODES[0];
    for (size_t i = 0; i < n; i++) {
        for (size_t j = i + 1; j < n; j++) {
            if (REASON_CODES[i].code == REASON_CODES[j].code)
                printf("  FAIL reason code %d is both %s and %s\n",
                       REASON_CODES[i].code, REASON_CODES[i].name, REASON_CODES[j].name);
            CHECK(REASON_CODES[i].code != REASON_CODES[j].code);
        }
    }
    /* The specific collision this test was written for. */
    CHECK(OCW_ERR_INVALID_MESSAGE != OCW_ERR_INVALID_DEVICE_TOKEN);
}

/* Every reason code the protocol defines has words a person reads (the client
 * shows them, not the server's text); a number that is no code has none. */
static void test_error_texts(void) {
    for (size_t i = 0; i < sizeof REASON_CODES / sizeof REASON_CODES[0]; i++) {
        const char *t = ocw_error_text((uint16_t)REASON_CODES[i].code);
        if (!t || !t[0]) printf("  FAIL no words for %s (%d)\n", REASON_CODES[i].name, REASON_CODES[i].code);
        CHECK(t && t[0]);
    }
    CHECK(ocw_error_text(65000) == NULL);
}

/* SUMMARIZE of a file (REQ-310): the scope and the attachment, round trip. */
static void test_summarize_file(void) {
    uint8_t frame[128];
    ocw_summarize in = { 7, 3, OCW_SUM_FILE, 0, 0, 0, 0x5150 };
    ROUNDTRIP(ocw_encode_summarize(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SUMMARIZE, h, p);
    ocw_summarize out;
    CHECK(ocw_decode_summarize(&p, &out) == OCW_OK && out.req_id == 7 && out.channel_id == 3 &&
          out.scope == OCW_SUM_FILE && out.attachment_id == 0x5150);
}

/* EDIT_SNIPPET and SNIPPET_EDITED (REQ-226): the swap asked for, and the
 * snippet's entry as it is now, its edited time with it. */
static void test_snippet_edit_frames(void) {
    uint8_t frame[512];
    {
        ocw_edit_snippet in = { 900, 41, 42 };
        ROUNDTRIP(ocw_encode_edit_snippet(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_EDIT_SNIPPET, h, p);
        ocw_edit_snippet out;
        CHECK(ocw_decode_edit_snippet(&p, &out) == OCW_OK && out.message_id == 900 && out.attachment_id == 41 && out.new_attachment_id == 42);
    }
    {
        ocw_snippet_edited in; memset(&in, 0, sizeof in);
        in.message_id = 900; in.channel_id = 3; in.attachment_id = 41;
        in.entry.id = 42; in.entry.filename = ocw_slice_str("notes.txt"); in.entry.mime = ocw_slice_str("text/plain");
        in.entry.size = 77; in.entry.media_kind = OCW_MEDIA_SNIPPET; in.entry.title = ocw_slice_str("Notes");
        in.entry.language = ocw_slice_str("c"); in.entry.edited_at_ms = 1767225600123ull;
        ROUNDTRIP(ocw_encode_snippet_edited(&w, OCW_PROTOCOL_VERSION, &in), OCW_MSG_SNIPPET_EDITED, h, p);
        ocw_snippet_edited out;
        CHECK(ocw_decode_snippet_edited(&p, &out) == OCW_OK && out.message_id == 900 && out.attachment_id == 41 &&
              out.entry.id == 42 && slice_eq_str(out.entry.title, "Notes") && slice_eq_str(out.entry.language, "c") &&
              out.entry.edited_at_ms == 1767225600123ull);
    }
}

int run_protocol_tests(void) {
    printf("test_protocol: primitives, handshake, auth, messaging, backfill,\n");
    printf("               error, size limits, malformed frames, version negotiation\n");
    test_reason_codes_unique();
    test_error_texts();
    test_primitives();
    test_device_token_ok();
    test_handshake_frames();
    test_pdm_frames();
    test_auth_frames();
    test_messaging_frames();
    test_reaction_frames();
    test_unfurl_frame();
    test_forward_frame();
    test_action_frames();
    test_poll_frames();
    test_todo_frames();
    test_thread_frames();
    test_broadcast_stored_frames();
    test_thread_list_frames();
    test_mark_all_read_frame();
    test_failed_frame_rolls_back();
    test_channel_description_frames();
    test_channel_frames();
    test_admin_frames();
    test_search_frames();
    test_sync_frames();
    test_clock_advance_frames();
    test_invite_addresses();
    test_search_exclude_frames();
    test_presence_frames();
    test_attachment_frames();
    test_file_frames();
    test_webhook_frames();
    test_group_frames();
    test_notify_frames();
    test_draft_frames();
    test_client_settings_frames();
    test_read_cursor_frames();
    test_storage_status_frames();
    test_usage_frames();
    test_user_mute_frames();
    test_profile_frames();
    test_tts_frames();
    test_scope_catalog();
    test_agent_frames();
    test_connection_frames();
    test_author_face_frames();
    test_outgoing_webhook_frames();
    test_app_frames();
    test_release_notes_frames();
    test_page_frames();
    test_preview_frames();
    test_call_frames();
    test_block_frames();
    test_profile_field_frames();
    test_message_version_frames();
    test_reminder_frames();
    test_summarize_frames();
    test_deleted_file_frames();
    test_linkifier_frames();
    test_out_of_office_frames();
    test_channel_manager_frames();
    test_emoji_rename_frames();
    test_backfill_and_error();
    test_size_limits();
    test_malformed();
    test_version_negotiation();
    test_heavy_queued();
    test_summarize_file();
    test_email_prefs();
    test_mail_frames();
    test_recap_frames();
    test_snippet_edit_frames();
    return failures;
}
