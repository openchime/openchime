/* build/fuzz-seeds <dir>: the harnesses' seed corpora (docs/details/TESTING.md,
 * "Fuzzing"). One frame per encoder, each over a zeroed message, so every
 * message type is in the corpus as the encoder writes it, into <dir>/frame/;
 * and into <dir>/framebuf/, streams of those frames under a few chunkings,
 * prefixed as tests/fuzzing/framebuf.c reads them; and for each pre-authentication
 * parser and the image decoders, a few real inputs of their kind, into
 * <dir>/<harness>/. make test-nightly seeds a
 * harness whose grown corpus is empty from it; a new message type's encoder is added
 * here as well as to tests/fuzzing/fuzz.h.
 *
 * Generated in the encoders' order in libs/ocwire/src/ocw/protocol.h; a typed encoder (one
 * that writes several message types) is called once per type. */

#include "ocw/protocol.h"
#include "ocx/hpke.h"
#include "e2e_keys.h"
#include "ocx/sframe.h"
#include "ocx/noise.h"
#include "ocx/ratchet.h"
#include "preview_samples.h"   /* small images made in memory */
#include "../../tests/test/wasm_mod.h"   /* WebAssembly modules made in memory */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <string.h>
#include <sys/stat.h>

#include "pk/pdfkit.tools.h"

#define V OCW_PROTOCOL_VERSION

static char g_dir[512];
static uint8_t g_buf[OCW_MAX_FRAME_SIZE];
static uint8_t g_stream[1u << 16];
static size_t g_stream_len;
static int g_written, g_failed;

static void put(const char *sub, const char *name, const uint8_t *a, size_t alen, const uint8_t *b, size_t blen) {
    char path[700];
    snprintf(path, sizeof path, "%s/%s/%s", g_dir, sub, name);
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(a, 1, alen, f) != alen || (blen && fwrite(b, 1, blen, f) != blen)) {
        fprintf(stderr, "seeds: cannot write %s\n", path);
        g_failed++;
    }
    if (f) fclose(f);
}

/* One encoded frame: into frame/, and onto the stream framebuf/ gets. */
static void frame(const char *name, ocw_result rc, const ocw_wbuf *w) {
    if (rc != OCW_OK) { fprintf(stderr, "seeds: %s did not encode (%d)\n", name, (int)rc); g_failed++; return; }
    put("frame", name, w->data, w->len, NULL, 0);
    if (g_stream_len + w->len <= sizeof g_stream) {
        memcpy(g_stream + g_stream_len, w->data, w->len);
        g_stream_len += w->len;
    }
    g_written++;
}
#define FRAME(name, call) do { ocw_wbuf w; ocw_wbuf_init(&w, g_buf, sizeof g_buf); \
        ocw_result rc_ = (call); frame(name, rc_, &w); } while (0)

/* The stream in `nsizes` chunk sizes, each a big-endian u16, as framebuf.c reads them. */
static void stream(const char *name, const uint16_t *sizes, size_t nsizes, size_t from, size_t len) {
    uint8_t head[17];
    head[0] = (uint8_t)(nsizes - 1);
    for (size_t i = 0; i < nsizes; i++) { head[1 + i * 2] = (uint8_t)(sizes[i] >> 8); head[2 + i * 2] = (uint8_t)sizes[i]; }
    if (from + len > g_stream_len) len = g_stream_len > from ? g_stream_len - from : 0;
    put("framebuf", name, head, 1 + nsizes * 2, g_stream + from, len);
}

/* One seed for a harness other than frame's: `n` byte runs written whole. */
static void seed(const char *harness, const char *name, const void *a, size_t alen, const void *b, size_t blen) {
    char sub[600];
    snprintf(sub, sizeof sub, "%s/%s", g_dir, harness);
    mkdir(sub, 0755);
    put(harness, name, a, alen, b, blen);
}
static void seed_str(const char *harness, const char *name, const char *text) {
    seed(harness, name, text, strlen(text), NULL, 0);
}
/* Two parts, as oc_fuzz_split reads them: the first prefixed by its length. */
static void seed_two(const char *harness, const char *name, const void *a, size_t alen, const void *b, size_t blen) {
    static uint8_t buf[8192];
    if (alen + blen + 2 > sizeof buf) return;
    buf[0] = (uint8_t)(alen >> 8); buf[1] = (uint8_t)alen;
    memcpy(buf + 2, a, alen);
    seed(harness, name, buf, alen + 2, b, blen);
}

/* The pre-authentication parsers' seeds: what each sees on a good day. */
static void preauth_seeds(void) {
    seed_str("http", "get", "GET / HTTP/1.1\r\nHost: acme.example\r\nAccept-Encoding: gzip, br\r\n\r\n");
    seed_str("http", "conditional", "GET /app.js HTTP/1.1\r\nHost: acme.example\r\nIf-None-Match: \"abc\", W/\"d\"\r\n\r\n");
    seed_str("http", "webhook-json", "POST /hooks/abc HTTP/1.1\r\nHost: acme.example\r\nContent-Type: application/json\r\n"
                                     "Content-Length: 27\r\n\r\n{\"text\":\"deploy \\u00e9 done\"}");
    seed_str("http", "webhook-plain", "POST /hooks/abc HTTP/1.1\r\nContent-Type: text/plain\r\nContent-Length: 5\r\n\r\nhello");
    /* The common chat-webhook format (ARCH-71): blocks, attachments, and a form. */
    seed_str("http", "webhook-blocks", "POST /hooks/abc HTTP/1.1\r\nContent-Type: application/json\r\n"
                                       "Content-Length: 74\r\n\r\n"
                                       "{\"blocks\":[{\"type\":\"header\",\"text\":{\"type\":\"plain_text\",\"text\":\"Alert\"}}]}");
    seed_str("http", "webhook-attachments", "POST /hooks/abc HTTP/1.1\r\nContent-Type: application/json\r\n"
                                            "Content-Length: 99\r\n\r\n"
                                            "{\"attachments\":[{\"title\":\"Build 41\",\"title_link\":\"https://ci.example/41\","
                                            "\"text\":\"<!here> failed\"}]}");
    seed_str("http", "webhook-form", "POST /hooks/abc HTTP/1.1\r\nContent-Type: application/x-www-form-urlencoded\r\n"
                                     "Content-Length: 35\r\n\r\npayload=%7B%22text%22%3A%22hi%22%7D");
    seed_str("http", "form", "POST /signin HTTP/1.1\r\nHost: acme.example\r\nOrigin: https://acme.example\r\n"
                             "Content-Type: application/x-www-form-urlencoded\r\nContent-Length: 19\r\n\r\nuser=ada&pass=x%20y");
    seed_str("http", "upgrade", "GET /ws HTTP/1.1\r\nHost: acme.example\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
                                "Sec-WebSocket-Protocol: openchime, x\r\n\r\n");

    static const uint8_t ws_small[] = { 0x82, 0x85, 1, 2, 3, 4, 'h' ^ 1, 'e' ^ 2, 'l' ^ 3, 'l' ^ 4, 'o' ^ 1 };
    static const uint8_t ws_ping[] = { 0x89, 0x80, 9, 9, 9, 9, 0x88, 0x80, 0, 0, 0, 0 };
    static uint8_t ws_mid[4 + 4 + 200], ws_big[10 + 4 + 300];
    ws_mid[0] = 0x02; ws_mid[1] = 0x80 | 126; ws_mid[2] = 0; ws_mid[3] = 200;
    ws_big[0] = 0x82; ws_big[1] = 0x80 | 127; ws_big[8] = 1; ws_big[9] = 44;
    seed("ws", "small", ws_small, sizeof ws_small, NULL, 0);
    seed("ws", "ping-close", ws_ping, sizeof ws_ping, NULL, 0);
    seed("ws", "fragment-16", ws_mid, sizeof ws_mid, ws_small, sizeof ws_small);
    seed("ws", "len-64", ws_big, sizeof ws_big, NULL, 0);

    static const uint8_t sig[12] = { 0x0D, 0x0A, 0x0D, 0x0A, 0x00, 0x0D, 0x0A, 0x51, 0x55, 0x49, 0x54, 0x0A };
    static uint8_t v4[16 + 12], v6[16 + 36], local[16], unix_[16 + 216];
    memcpy(v4, sig, 12);  v4[12] = 0x21; v4[13] = 0x11; v4[15] = 12;
    v4[16] = 203; v4[17] = 0; v4[18] = 113; v4[19] = 7; v4[20] = 10; v4[23] = 1; v4[24] = 0x1F; v4[25] = 0x90; v4[26] = 0x01; v4[27] = 0xBB;
    memcpy(v6, sig, 12);  v6[12] = 0x21; v6[13] = 0x21; v6[15] = 36; v6[16] = 0x20; v6[17] = 0x01; v6[18] = 0x0d; v6[19] = 0xb8; v6[31] = 1;
    memcpy(local, sig, 12); local[12] = 0x20;
    memcpy(unix_, sig, 12); unix_[12] = 0x21; unix_[13] = 0x31; unix_[14] = 0; unix_[15] = 216;
    seed("proxy", "tcp4", v4, sizeof v4, "\x16\x03\x01", 3);
    seed("proxy", "tcp6", v6, sizeof v6, NULL, 0);
    seed("proxy", "local", local, sizeof local, NULL, 0);
    seed("proxy", "unix", unix_, sizeof unix_, NULL, 0);

    static const char claims[] = "{\"iss\":\"https://accounts.google.com\",\"aud\":\"client-1\",\"sub\":\"1234\","
        "\"email\":\"ada@acme.example\",\"email_verified\":\"true\",\"name\":\"Ada \\u00c9\",\"nonce\":\"n-1\","
        "\"iat\":1799999990,\"exp\":1800000300,\"hd\":\"acme.example\",\"amr\":[\"pwd\",\"mfa\"]}";
    static const char jwks[] = "{\"keys\":[{\"kty\":\"EC\",\"crv\":\"P-256\",\"kid\":\"k1\",\"use\":\"sig\","
        "\"x\":\"DqHKx-q7OAQmDqj5y9NaFRRyMFoHtdCjHSfxAGUIA98\",\"y\":\"uFFNNuB01X8MZQMhCfwGbiW8iRuQ67WxHBF0lXV9VNQ\"},"
        "{\"kty\":\"RSA\",\"kid\":\"r1\",\"n\":\"sXchDaQebHnPiGvyDOAT4saGEUetSyo9MKLOoWFsueri23bOdgWp4Dy1Wl\",\"e\":\"AQAB\"}]}";
    seed_str("json", "claims", claims);
    seed_str("json", "jwks", jwks);
    seed_str("feed", "rss", "<?xml version=\"1.0\"?><rss version=\"2.0\"><channel><title>News &amp; notes</title>"
             "<item><title>Two</title><link>https://a.example/2</link><guid>2</guid><description><![CDATA[<p>x</p>]]></description></item>"
             "<item><title>One</title><link>https://a.example/1</link></item></channel></rss>");
    seed_str("feed", "atom", "<feed xmlns=\"http://www.w3.org/2005/Atom\"><title>Blog</title><entry><title>A</title><id>tag:a</id>"
             "<link rel=\"alternate\" href=\"https://b.example/a?x=1&amp;y=2\"/><summary>&#x2014;</summary></entry></feed>");
    seed_str("webapi", "form", "\x02limit=2\nchannel=C1&text=hello%20%3C%40U42%3E&ts=1780326902.000007&cursor=aDo3OjA");
    seed_str("webapi", "json", "\x01\n{\"channel\":\"C1\",\"text\":\"a \\\"b\\\" \\u00e9\",\"limit\":20,\"inclusive\":true,\"files\":[{\"id\":\"F9\"}]}");
    seed_str("webapi", "query", "\x04types=public_channel,private_channel&limit=0&oldest=1780326900");
    seed_str("json", "nested", "[{\"a\":[1,2,{\"b\":null}],\"c\":true,\"d\":\"\\ud83d\\ude00\\n\\\"\"},-0.5e3,18446744073709551615]");

    /* A "none" attestation, and a P-256 COSE key, as a browser makes them. */
    static const uint8_t att[] = { 0xA3, 0x63, 'f', 'm', 't', 0x64, 'n', 'o', 'n', 'e', 0x67, 'a', 't', 't', 'S', 't', 'm', 't', 0xA0,
                                   0x68, 'a', 'u', 't', 'h', 'D', 'a', 't', 'a', 0x58, 0x25,
                                   1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32, 0x45, 0,0,0,1 };
    static const uint8_t cose[] = { 0xA5, 0x01, 0x02, 0x03, 0x26, 0x20, 0x01, 0x21, 0x58, 0x20,
                                    1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,
                                    0x22, 0x58, 0x20,
                                    1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32 };
    seed("cbor", "attestation", att, sizeof att, NULL, 0);
    seed("cbor", "cose-key", cose, sizeof cose, NULL, 0);
    static const uint8_t misc[] = { 0x9F, 0x01, 0x82, 0x02, 0x03, 0xFF, 0xC1, 0x1A, 0x5F, 0x00, 0x00, 0x00, 0xF9, 0x3C, 0x00, 0x3B, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    seed("cbor", "kinds", misc, sizeof misc, NULL, 0);

    seed_str("jwt", "es256", "eyJhbGciOiJFUzI1NiIsInR5cCI6IkpXVCIsImtpZCI6ImxRY2pzNVBNV3RmeDdfVi1kSEFEQTNldWhHLUppb3BiOTJDNWhQclRtWU0ifQ"
             ".eyJpc3MiOiJodHRwczovL2F1dGgub3BlbmNoaW1lLmlvIiwiYXVkIjoiYWNtZS5leGFtcGxlIiwic3ViIjoiZ29vZ2xlfDQyIiwiZXhwIjoxODAwMDAwMjAwLCJpYXQiOjE3OTk5OTk5OTB9"
             ".AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
    seed_str("jwt", "none", "eyJhbGciOiJub25lIn0.eyJzdWIiOiJ4In0.");

    /* An app's WebAssembly module, past its first eight bytes, as the wasm
     * harness takes it: one that answers, one that calls the host, one that
     * keeps a global and has oc_init, one that loops. */
    {
        static uint8_t m[2048];
        static const wm_spec S[] = {
            { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_ECHO) } },
            { .imports = WM_CALL | WM_RESULT, .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_CALLER) } },
            { .pages = 1, .global = 1, .data_at = 2048, .data = "ready", .nf = 3,
              .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_READY), WM_F("oc_init", 2, WM_INIT) } },
            { .pages = 1, .nf = 2, .f = { WM_F("oc_alloc", 0, WM_ALLOC), WM_F("oc_dispatch", 1, WM_COUNT) } },
        };
        static const char *const NAME[] = { "echo", "caller", "init", "count" };
        for (size_t i = 0; i < sizeof S / sizeof S[0]; i++) {
            size_t n = wm_build(&S[i], m, sizeof m);
            if (n > 8) seed("wasm", NAME[i], m + 8, n - 8, NULL, 0);
        }
    }

    /* An app in Python: classes, generators, text, long integers and what each limit stops. */
    seed_str("python", "language", "import json, re\nclass A:\n    def __init__(self, n):\n        self.n = n\n    def __repr__(self):\n        return f'<{self.n:>4}>'\n"
             "def gen(n):\n    for i in range(n):\n        x = yield i * 2 ** 70\ntry:\n    print(sorted(gen(9), key=lambda v: -v), {**{'a': 1}}, [*'ab'])\n"
             "except (ValueError, TypeError) as e:\n    raise\nfinally:\n    pass\ndef dispatch(s):\n    d = json.loads(s)\n    m = re.search('(\\w+)', s)\n"
             "    return json.dumps([d, m.groups(), repr(A(3)), 'a-b'.split('-')[::-1], '%05.2f' % 1.5, b'x\\x00'.hex()])\n");
    seed_str("python", "async", "async def f(a, *b, c=1, **d):\n    return a\nasync def g():\n    return await f(2, c=3)\ndef dispatch(s):\n    try:\n        g().send(None)\n"
             "    except StopIteration as e:\n        return __host('ab', str(e.value))\n    with 1 as x:\n        del x\n");
    seed_str("python", "stopped", "n = 0\ndef dispatch(s):\n    global n\n    n += 1\n    while n == 1:\n        ('a' * 200000).find('a' * 100000 + 'b')\n    a = []\n    for i in range(5000):\n        a = [a, str(i)]\n    return repr(a)\n");

    /* An app's manifest, each kind, and Block Kit as an app sends it. */
    seed_str("manifest", "external", "{\"schema\":1,\"id\":\"standup\",\"name\":\"Standup\",\"description\":\"Daily updates.\",\"version\":\"1.0.0\","
             "\"developer\":{\"name\":\"Me\",\"url\":\"https://me.example\"},\"type\":\"external\",\"delivery\":\"http\","
             "\"urls\":{\"events\":\"https://me.example/ev\",\"interactivity\":\"https://me.example/ix\"},\"scopes\":[\"chat:write\",\"commands\"],"
             "\"events\":[\"message\",\"app_mention\"],\"commands\":[{\"name\":\"standup\",\"description\":\"Post\",\"scope\":\"workspace\"}],"
             "\"shortcuts\":[{\"type\":\"message\",\"name\":\"Save\",\"callback_id\":\"save\",\"description\":\"Save it\"}]}");
    seed_str("manifest", "in-workspace", "{\"schema\":1,\"id\":\"pager\",\"name\":\"Pager\",\"description\":\"Pages.\",\"version\":\"1.0.0\","
             "\"developer\":{\"name\":\"Ops\",\"email\":\"ops@example.org\"},\"type\":\"in-workspace\",\"entry\":\"main.js\","
             "\"scopes\":[\"chat:write\"],\"outbound_hosts\":[\"api.pager.example\"],\"secrets\":[{\"name\":\"KEY\",\"description\":\"k\"}],"
             "\"schedules\":[{\"name\":\"daily\",\"cron\":\"0 9 * * 1-5\"},{\"name\":\"tick\",\"every\":60}],\"inbound_webhook\":true,"
             "\"auth_providers\":[{\"id\":\"pager\",\"name\":\"Pager\",\"authorize_url\":\"https://pager.example/a\",\"token_url\":\"https://pager.example/t\"}]}");
    seed_str("blocks", "message", "[{\"type\":\"header\",\"text\":{\"type\":\"plain_text\",\"text\":\"Hi\"}},{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\","
             "\"text\":\"*b* <https://x|y>\"},\"accessory\":{\"type\":\"overflow\",\"action_id\":\"o\",\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"A\"},\"value\":\"a\"}]}},"
             "{\"type\":\"actions\",\"elements\":[{\"type\":\"button\",\"action_id\":\"b\",\"text\":{\"type\":\"plain_text\",\"text\":\"Go\"},\"style\":\"primary\","
             "\"confirm\":{\"title\":{\"type\":\"plain_text\",\"text\":\"Sure?\"},\"text\":{\"type\":\"plain_text\",\"text\":\"x\"},\"confirm\":{\"type\":\"plain_text\",\"text\":\"Yes\"},"
             "\"deny\":{\"type\":\"plain_text\",\"text\":\"No\"}}},{\"type\":\"datepicker\",\"action_id\":\"d\",\"initial_date\":\"2026-01-02\"}]},{\"type\":\"divider\"},"
             "{\"type\":\"context\",\"elements\":[{\"type\":\"mrkdwn\",\"text\":\"<!date^1780000000^{date}|x>\"}]},"
             "{\"type\":\"table\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"a\"},{\"type\":\"raw_text\",\"text\":\"b\"}]]}]");
    seed_str("blocks", "modal", "{\"type\":\"modal\",\"callback_id\":\"m\",\"title\":{\"type\":\"plain_text\",\"text\":\"T\"},\"submit\":{\"type\":\"plain_text\",\"text\":\"OK\"},"
             "\"blocks\":[{\"type\":\"input\",\"block_id\":\"i\",\"label\":{\"type\":\"plain_text\",\"text\":\"Name\"},\"element\":{\"type\":\"plain_text_input\",\"action_id\":\"n\"}},"
             "{\"type\":\"input\",\"block_id\":\"c\",\"label\":{\"type\":\"plain_text\",\"text\":\"Pick\"},\"element\":{\"type\":\"multi_static_select\",\"action_id\":\"p\","
             "\"options\":[{\"text\":{\"type\":\"plain_text\",\"text\":\"1\"},\"value\":\"1\"}]}}]}");
    /* The newer blocks: a layout holding a card carousel, a container, a data table and a chart; feedback and icon buttons; a plan. */
    seed_str("blocks", "newer", "[{\"type\":\"layout\",\"label\":\"L\",\"grid_lines\":\"rows\",\"rows\":["
             "{\"items\":[{\"block\":{\"type\":\"carousel\",\"elements\":[{\"type\":\"card\",\"title\":{\"type\":\"plain_text\",\"text\":\"A\"},"
             "\"slack_icon\":{\"type\":\"icon\",\"name\":\"bot\"},\"actions\":[{\"type\":\"button\",\"action_id\":\"c\",\"text\":{\"type\":\"plain_text\",\"text\":\"Go\"}}]}]},\"width\":\"wide\"},"
             "{\"block\":{\"type\":\"container\",\"title\":{\"type\":\"plain_text\",\"text\":\"C\"},\"is_collapsible\":true,\"child_blocks\":[{\"type\":\"divider\"}]},\"width\":\"narrow\"}]},"
             "{\"items\":[{\"block\":{\"type\":\"data_table\",\"caption\":\"T\",\"page_size\":2,\"rows\":[[{\"type\":\"raw_text\",\"text\":\"h\"},"
             "{\"type\":\"raw_text\",\"text\":\"n\"}],[{\"type\":\"raw_text\",\"text\":\"a\"},{\"type\":\"raw_number\",\"value\":2,\"text\":\"2\"}],"
             "[{\"type\":\"rich_text\",\"elements\":[{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"citation\",\"url\":\"https://x\",\"text\":\"1\",\"details\":{}}]}]},"
             "{\"type\":\"action_cell\",\"element\":{\"type\":\"button\",\"action_id\":\"r\",\"text\":{\"type\":\"plain_text\",\"text\":\"Open\"}}}]]}}]},"
             "{\"items\":[{\"block\":{\"type\":\"data_visualization\",\"title\":\"V\",\"chart\":{\"type\":\"bar\",\"axis_config\":{\"categories\":[\"x\",\"y\"]},"
             "\"series\":[{\"name\":\"s\",\"data\":[{\"label\":\"x\",\"value\":1},{\"label\":\"y\",\"value\":-2}]}]}},\"width\":\"wide\"}]}],"
             "\"fallback\":[{\"type\":\"section\",\"text\":{\"type\":\"plain_text\",\"text\":\"L\"}}]},"
             "{\"type\":\"context_actions\",\"elements\":[{\"type\":\"feedback_buttons\",\"action_id\":\"f\",\"positive_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Up\"},\"value\":\"u\"},"
             "\"negative_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Down\"},\"value\":\"d\"}},{\"type\":\"icon_button\",\"icon\":\"trash\",\"action_id\":\"t\",\"text\":{\"type\":\"plain_text\",\"text\":\"Del\"},"
             "\"visible_to_user_ids\":[\"U1\"]}]},{\"type\":\"data_visualization\",\"title\":\"P\",\"chart\":{\"type\":\"pie\",\"segments\":[{\"label\":\"a\",\"value\":1}]}},"
             "{\"type\":\"plan\",\"title\":\"P\",\"tasks\":[{\"task_id\":\"1\",\"title\":\"t\",\"status\":\"complete\",\"sources\":[{\"type\":\"url_source\",\"url\":\"https://x\",\"text\":\"s\"}]}]}]");
    seed_str("blocks", "home-alert", "{\"type\":\"home\",\"blocks\":[{\"type\":\"alert\",\"text\":{\"type\":\"plain_text\",\"text\":\"Careful\"},\"level\":\"warning\"},"
             "{\"type\":\"input\",\"label\":{\"type\":\"plain_text\",\"text\":\"N\"},\"element\":{\"type\":\"rich_text_input\",\"action_id\":\"n\",\"max_lines\":4}}]}");

    static const char cdata[] = "{\"type\":\"webauthn.create\",\"challenge\":\"Y2hhbGxlbmdl\",\"origin\":\"https://acme.example\",\"crossOrigin\":false}";
    seed_two("webauthn", "register", cdata, strlen(cdata), att, sizeof att);
    /* A sign-in (an assertion): its client data, the authenticator data
     * (rpIdHash, flags with user presence, a counter), an ES256 signature's DER
     * shape, and the P-256 COSE key above; four parts, as oc_fuzz_split reads
     * them. */
    {
        static const char gdata[] = "{\"type\":\"webauthn.get\",\"challenge\":\"Y2hhbGxlbmdl\",\"origin\":\"https://acme.example\"}";
        static uint8_t authd[37], sig[72], buf[1024];
        for (int i = 0; i < 32; i++) authd[i] = (uint8_t)(i + 1);
        authd[32] = 0x05; authd[36] = 2;
        sig[0] = 0x30; sig[1] = 0x46; sig[2] = 0x02; sig[3] = 0x21; sig[4] = 0x00;
        for (int i = 5; i < 37; i++) sig[i] = (uint8_t)(i * 7);
        sig[37] = 0x02; sig[38] = 0x21; sig[39] = 0x00;
        for (int i = 40; i < 72; i++) sig[i] = (uint8_t)(i * 3);
        const void *part[3] = { gdata, authd, sig };
        size_t plen[3] = { strlen(gdata), sizeof authd, sizeof sig }, n = 0;
        for (int k = 0; k < 3; k++) {
            buf[n++] = (uint8_t)(plen[k] >> 8); buf[n++] = (uint8_t)plen[k];
            memcpy(buf + n, part[k], plen[k]); n += plen[k];
        }
        seed("webauthn", "assert", buf, n, cose, sizeof cose);
    }
    seed_two("idtoken", "token-jwks", "eyJhbGciOiJSUzI1NiIsImtpZCI6InIxIn0.eyJzdWIiOiIxMjM0In0.c2ln", 58, jwks, strlen(jwks));
}


/* The session harness's seeds (tests/fuzzing/session.c): its control byte -- the
 * account in the low bit (0 the owner, 1 the member), then where the sign-in
 * goes -- and up to eight runs of frames, each but the last prefixed by its
 * length, as oc_fuzz_split reads them. Each run here is one whole frame, and
 * the conversation is the default channel, where both accounts are. The first
 * message the copy of the database is given is SESSION_FIRST_MSG, which the
 * reply, the reaction, the edit and the delete name. */
#define SESSION_FIRST_MSG 1u
#define SESSION_CHANNEL   1u   /* the default channel, OCD_DEFAULT_CHANNEL in libs/openchimed/src/ocd/dbwriter.h */
static uint8_t g_sess[1u << 16];
static size_t g_sess_len, g_sess_runs;
static void sess_begin(uint8_t control) { g_sess[0] = control; g_sess_len = 1; g_sess_runs = 0; }
static void sess_run(ocw_result rc, const ocw_wbuf *w) {
    if (rc != OCW_OK || g_sess_len + 2 + w->len > sizeof g_sess || g_sess_runs >= 7) { g_failed++; return; }
    g_sess[g_sess_len++] = (uint8_t)(w->len >> 8);
    g_sess[g_sess_len++] = (uint8_t)w->len;
    memcpy(g_sess + g_sess_len, w->data, w->len);
    g_sess_len += w->len;
    g_sess_runs++;
}
static void sess_end(const char *name) { seed("session", name, g_sess, g_sess_len, NULL, 0); }
#define RUN(call) do { ocw_wbuf w; ocw_wbuf_init(&w, g_buf, sizeof g_buf); ocw_result rc_ = (call); sess_run(rc_, &w); } while (0)

static void session_seeds(void) {
    static ocw_send send; memset(&send, 0, sizeof send);
    send.channel_id = SESSION_CHANNEL; memset(send.idem, 0x51, OCW_IDEM_SIZE);
    send.body = ocw_slice_str("hello, **everyone** -- see https://example.com/a");
    static ocw_send_reply reply; memset(&reply, 0, sizeof reply);
    reply.channel_id = SESSION_CHANNEL; memset(reply.idem, 0x52, OCW_IDEM_SIZE);
    reply.parent_id = SESSION_FIRST_MSG; reply.body = ocw_slice_str("a reply in the thread");
    ocw_react react = { SESSION_CHANNEL, SESSION_FIRST_MSG, ocw_slice_str("thumbsup"), OCW_REACT_ADD };
    ocw_edit edit = { SESSION_CHANNEL, SESSION_FIRST_MSG, ocw_slice_str("hello again, edited") };
    ocw_delete del = { SESSION_CHANNEL, SESSION_FIRST_MSG };
    ocw_create_channel cc = { ocw_slice_str("release-planning"), 1, {0}, {0} };
    static ocw_search search; memset(&search, 0, sizeof search);
    search.query = ocw_slice_str("hello"); search.limit = 20;

    sess_begin(0x00); sess_end("signin");
    sess_begin(0x00); RUN(ocw_encode_send(&w, V, &send)); sess_end("post");
    sess_begin(0x01); RUN(ocw_encode_send(&w, V, &send)); sess_end("post-member");
    sess_begin(0x00); RUN(ocw_encode_send(&w, V, &send)); RUN(ocw_encode_send_reply(&w, V, &reply)); sess_end("thread-reply");
    sess_begin(0x00); RUN(ocw_encode_send(&w, V, &send)); RUN(ocw_encode_react(&w, V, &react)); sess_end("reaction");
    sess_begin(0x00); RUN(ocw_encode_send(&w, V, &send)); RUN(ocw_encode_edit(&w, V, &edit)); RUN(ocw_encode_delete(&w, V, &del));
    sess_end("edit-delete");
    sess_begin(0x00); RUN(ocw_encode_create_channel(&w, V, &cc)); sess_end("channel-create");
    sess_begin(0x01); RUN(ocw_encode_create_channel(&w, V, &cc)); sess_end("channel-create-member");
    sess_begin(0x00); RUN(ocw_encode_send(&w, V, &send)); RUN(ocw_encode_search(&w, V, &search)); sess_end("search");
    /* Before the sign-in: a frame that needs one, which the connection is
     * closed for; and never signed in at all. */
    sess_begin(0x02); RUN(ocw_encode_send(&w, V, &send)); sess_end("before-signin");
    sess_begin(0x0e); RUN(ocw_encode_list_channels(&w, V)); sess_end("never-signed-in");
}
#undef RUN

/* --- The end-to-end encryption harnesses' seeds (noise, ratchet, sframe, hpke) ----
 * Real inputs made with the fixed keys the harnesses use (tests/fuzzing/e2e_keys.h),
 * each checked here with the real functions before it is written: a seed that
 * does not open or complete is a failure of the tool, so the corpus always
 * reaches past the authentication checks. */

/* `n` parts, as oc_fuzz_split reads them: each but the last prefixed by its length. */
static void seed_parts(const char *harness, const char *name, const uint8_t *const *p, const size_t *pl, size_t n) {
    static uint8_t buf[1u << 17];
    size_t at = 0;
    for (size_t i = 0; i < n; i++) {
        if (at + 2 + pl[i] > sizeof buf) { g_failed++; return; }
        if (i + 1 < n) { buf[at++] = (uint8_t)(pl[i] >> 8); buf[at++] = (uint8_t)pl[i]; }
        memcpy(buf + at, p[i], pl[i]);
        at += pl[i];
    }
    seed(harness, name, buf, at, NULL, 0);
}
#define E2E_CHECK(cond, why) do { if (!(cond)) { fprintf(stderr, "seeds: %s\n", (why)); g_failed++; return; } } while (0)

static void noise_seeds(void) {
    static ocx_noise_hs ini, rsp;
    static ocx_noise_result ra, rb;
    static uint8_t m1[256], m2[256], m3[256], pay[256];
    size_t l1, l2, l3, pn;
    E2E_CHECK(ocx_noise_xx_init_with(&ini, 1, OC_FZ_PROLOGUE, sizeof OC_FZ_PROLOGUE, OC_FZ_INI_S, OC_FZ_INI_E) == 0 &&
              ocx_noise_xx_init_with(&rsp, 0, OC_FZ_PROLOGUE, sizeof OC_FZ_PROLOGUE, OC_FZ_RSP_S, OC_FZ_RSP_E) == 0,
              "noise: the fixed keys did not start a handshake");
    /* The payloads the harness's own sides write: "i" and "r". */
    E2E_CHECK(ocx_noise_xx_write(&ini, (const uint8_t *)"i", 1, m1, sizeof m1, &l1) == 0 &&
              ocx_noise_xx_read(&rsp, m1, l1, pay, sizeof pay, &pn) == 0 &&
              ocx_noise_xx_write(&rsp, (const uint8_t *)"r", 1, m2, sizeof m2, &l2) == 0 &&
              ocx_noise_xx_read(&ini, m2, l2, pay, sizeof pay, &pn) == 0 &&
              ocx_noise_xx_write(&ini, (const uint8_t *)"i", 1, m3, sizeof m3, &l3) == 0 &&
              ocx_noise_xx_read(&rsp, m3, l3, pay, sizeof pay, &pn) == 0 &&
              ocx_noise_xx_split(&ini, &ra) == 0 && ocx_noise_xx_split(&rsp, &rb) == 0,
              "noise: the handshake did not complete");
    static const char to_rsp[] = "hello from the initiator", to_ini[] = "hello from the responder";
    uint8_t c_rsp[sizeof to_rsp + OCX_NOISE_TAGLEN], c_ini[sizeof to_ini + OCX_NOISE_TAGLEN], back[64];
    E2E_CHECK(ocx_noise_encrypt(&ra.send, NULL, 0, (const uint8_t *)to_rsp, sizeof to_rsp, c_rsp) == 0 &&
              ocx_noise_encrypt(&rb.send, NULL, 0, (const uint8_t *)to_ini, sizeof to_ini, c_ini) == 0,
              "noise: the transport did not encrypt");
    ocx_noise_cipher r1 = rb.recv, r2 = ra.recv;
    E2E_CHECK(ocx_noise_decrypt(&r1, NULL, 0, c_rsp, sizeof c_rsp, back) == 0 &&
              ocx_noise_decrypt(&r2, NULL, 0, c_ini, sizeof c_ini, back) == 0,
              "noise: the transport did not decrypt");
    const uint8_t *p[5] = { m1, m3, m2, c_rsp, c_ini };
    size_t pl[5] = { l1, l3, l2, sizeof c_rsp, sizeof c_ini };
    seed_parts("noise", "handshake", p, pl, 5);
    size_t first[5] = { l1, 0, 0, 0, 0 };   /* the first message alone */
    seed_parts("noise", "first-message", p, first, 5);
}

static void ratchet_seeds(void) {
    static ocx_ratchet alice, bob;
    uint8_t bob_pk[OCX_RATCHET_KEYLEN];
    E2E_CHECK(ocx_x25519_public(OC_FZ_BOB_SK, bob_pk) == 0 &&
              ocx_ratchet_init_alice(&alice, OC_FZ_RK, bob_pk, OC_FZ_AD) == 0,
              "ratchet: the fixed keys did not start Alice");
    static const char *const text[3] = { "first", "second, a little longer", "third" };
    static uint8_t msg[3][OCX_RATCHET_HEADERLEN + 64];
    size_t ml[3];
    for (int i = 0; i < 3; i++) {
        size_t tl = strlen(text[i]);
        E2E_CHECK(ocx_ratchet_encrypt(&alice, (const uint8_t *)text[i], tl, msg[i], msg[i] + OCX_RATCHET_HEADERLEN) == 0,
                  "ratchet: Alice did not encrypt");
        ml[i] = OCX_RATCHET_HEADERLEN + tl + OCX_RATCHET_TAGLEN;
    }
    /* In order, and the third before the second: Bob opens each, as the harness's Bob will. */
    static const int order[2][3] = { { 0, 1, 2 }, { 0, 2, 1 } };
    static const char *const names[2] = { "in-order", "out-of-order" };
    for (int s = 0; s < 2; s++) {
        E2E_CHECK(ocx_ratchet_init_bob(&bob, OC_FZ_RK, OC_FZ_BOB_SK, bob_pk, OC_FZ_AD) == 0, "ratchet: Bob did not start");
        const uint8_t *p[3]; size_t pl[3];
        for (int k = 0; k < 3; k++) {
            int i = order[s][k];
            uint8_t pt[64];
            E2E_CHECK(ocx_ratchet_decrypt(&bob, msg[i], msg[i] + OCX_RATCHET_HEADERLEN, ml[i] - OCX_RATCHET_HEADERLEN, pt) == 0,
                      "ratchet: Bob did not open a message");
            p[k] = msg[i]; pl[k] = ml[i];
        }
        seed_parts("ratchet", names[s], p, pl, 3);
    }
    ocx_ratchet_wipe(&alice);
    ocx_ratchet_wipe(&bob);
}

static void sframe_seeds(void) {
    ocx_sframe_key k;
    E2E_CHECK(ocx_sframe_key_init(&k, OC_FZ_SFRAME_KID, OC_FZ_SFRAME_BASE, sizeof OC_FZ_SFRAME_BASE) == 0,
              "sframe: the fixed key did not derive");
    static const uint64_t ctrs[2] = { 3, 0x1234567890ull };   /* in the config byte, and eight bytes long */
    static const char *const names[2] = { "short-ctr", "long-ctr" };
    static const uint8_t meta[] = "call 7 video";
    static const uint8_t frame[] = "a packet of encoded video, padded out a little";
    for (int i = 0; i < 2; i++) {
        uint8_t pkt[sizeof frame + OCX_SFRAME_OVERHEAD], back[sizeof frame];
        size_t n = 0, bn = 0;
        uint64_t got = 0;
        E2E_CHECK(ocx_sframe_encrypt(&k, ctrs[i], meta, sizeof meta, frame, sizeof frame, pkt, sizeof pkt, &n) == 0 &&
                  ocx_sframe_decrypt(&k, meta, sizeof meta, pkt, n, back, sizeof back, &bn, &got) == 0 && got == ctrs[i],
                  "sframe: the packet did not open");
        /* A header with a short KID and CTR, and the packet's own; counters for
         * the window: a run, a repeat, one a window later, one far back. */
        uint8_t hdr[OCX_SFRAME_HDR_MAX];
        size_t hl = i == 0 ? ocx_sframe_header_encode(5, 2, hdr) : ocx_sframe_header_encode(OC_FZ_SFRAME_KID, ctrs[i], hdr);
        static const uint64_t window[6] = { 1, 2, 2, 1030, 5, 3 };
        uint8_t wbytes[sizeof window];
        for (int w = 0; w < 6; w++)
            for (int b = 0; b < 8; b++) wbytes[w * 8 + b] = (uint8_t)(window[w] >> (56 - 8 * b));
        const uint8_t *p[4] = { hdr, meta, pkt, wbytes };
        size_t pl[4] = { hl, sizeof meta, n, sizeof wbytes };
        seed_parts("sframe", names[i], p, pl, 4);
    }
    ocx_sframe_key_wipe(&k);
}

static void hpke_seeds(void) {
    uint8_t pk_r[OCX_X25519_LEN], pk_s[OCX_X25519_LEN], enc[OCX_X25519_LEN];
    static const uint8_t media_key[16] = { 0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe,
                                           0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef };
    static const uint8_t aad[] = "call 7 epoch 2";
    uint8_t ct[sizeof media_key + OCX_HPKE_TAG_LEN], back[sizeof media_key];
    E2E_CHECK(ocx_x25519_public(OC_FZ_HPKE_R, pk_r) == 0 && ocx_x25519_public(OC_FZ_HPKE_S, pk_s) == 0 &&
              ocx_hpke_seal_auth_with(OC_FZ_HPKE_E, pk_r, OC_FZ_HPKE_S, OC_FZ_HPKE_INFO, sizeof OC_FZ_HPKE_INFO,
                                     aad, sizeof aad, media_key, sizeof media_key, enc, ct) == 0 &&
              ocx_hpke_open_auth(enc, OC_FZ_HPKE_R, pk_s, OC_FZ_HPKE_INFO, sizeof OC_FZ_HPKE_INFO,
                                aad, sizeof aad, ct, sizeof ct, back) == 0,
              "hpke: the sealed key did not open");
    const uint8_t *p[4] = { enc, OC_FZ_HPKE_INFO, aad, ct };
    size_t pl[4] = { sizeof enc, sizeof OC_FZ_HPKE_INFO, sizeof aad, sizeof ct };
    seed_parts("hpke", "media-key", p, pl, 4);
}
#undef E2E_CHECK

/* The image harness's: a small JPEG, PNG (with alpha and without) and WebP
 * (lossy and lossless), each larger than the harness's boxes so it is
 * decoded and made into previews; and a PDF of two pages. */
static void seed_images(void) {
    struct { const char *name; uint8_t *p; size_t n; } img[6];
    img[0].name = "jpeg";          img[0].p = sample_jpeg(48, 32, &img[0].n);
    img[1].name = "png";           img[1].p = sample_png(48, 32, 0, &img[1].n);
    img[2].name = "png-alpha";     img[2].p = sample_png(48, 32, 1, &img[2].n);
    img[3].name = "webp";          img[3].p = sample_webp(48, 32, 0, &img[3].n);
    img[4].name = "webp-lossless"; img[4].p = sample_webp(48, 32, 1, &img[4].n);
    img[5].name = "pdf";           img[5].p = sample_pdf(2, &img[5].n);
    for (int i = 0; i < 6; i++) {
        if (img[i].p) seed("image", img[i].name, img[i].p, img[i].n, NULL, 0);
        free(img[i].p);
    }
}

/* pdfkit's harnesses: its fixture pages as they are; the streams of filters.pdf and the
 * fonts of embedded.pdf out of them, each after the byte that says which it is. */
static uint8_t *file_of(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    uint8_t *b = NULL;
    *n = 0;
    if (f && fseek(f, 0, SEEK_END) == 0) {
        long l = ftell(f);
        rewind(f);
        if (l > 0 && (b = malloc((size_t)l))) *n = fread(b, 1, (size_t)l, f);
    }
    if (f) fclose(f);
    if (!b) { fprintf(stderr, "seeds: cannot read %s\n", path); g_failed++; }
    return b;
}
static void pdf_seeds(void) {
    static const char *const SUB[] = { "pdfkit_parse", "pdfkit_render", "pdfkit_filters", "pdfkit_fonts" };
    static const char *const FROM = "libs/pdfkit/tests/test/data";
    /* filters.pdf's streams in the order of its list, as pdfkit_filters.c numbers them; 255 for one it has no number for. */
    static const uint8_t AS[] = { 0, 1, 2, 3, 4, 5, 255, 6, 7, 8, 9, 10, 9, 12, 12, 13, 13, 14, 14 };
    static const struct { int num; uint8_t as; const char *name; } FONT[] = { { 5, 0, "truetype" }, { 6, 2, "type1" }, { 7, 1, "cff" }, { 9, 4, "cmap" }, { 10, 1, "cff_cid" } };
    char path[700];
    for (int i = 0; i < 4; i++) { snprintf(path, sizeof path, "%s/%s", g_dir, SUB[i]); if (mkdir(path, 0755) && errno != EEXIST) { g_failed++; return; } }
    DIR *dir = opendir(FROM);
    if (!dir) { fprintf(stderr, "seeds: no %s: run it from the tree's root\n", FROM); g_failed++; return; }
    for (struct dirent *e; (e = readdir(dir)); ) {
        size_t l = strlen(e->d_name), n;
        if (l < 4 || strcmp(e->d_name + l - 4, ".pdf") != 0) continue;
        snprintf(path, sizeof path, "%s/%s", FROM, e->d_name);
        uint8_t *b = file_of(path, &n);
        for (int i = 0; b && i < 2; i++) put(SUB[i], e->d_name, b, n, NULL, 0);
        if (b) g_written += 2;
        free(b);
    }
    closedir(dir);
    for (int k = 0; k < 2; k++) {
        size_t n;
        snprintf(path, sizeof path, "%s/%s", FROM, k ? "embedded.pdf" : "filters.pdf");
        uint8_t *b = file_of(path, &n);
        pk_context *c = pk_new_context(NULL);
        pk_err err = PK_OK;
        pk_document *d = b ? pk_open_document(c, b, n, NULL, &err) : NULL;
        if (!d) g_failed++;
        else for (int i = 0; i < (int)(k ? sizeof FONT / sizeof FONT[0] : sizeof AS); i++) {
            uint8_t as = k ? FONT[i].as : AS[i];
            char name[32];
            size_t sn;
            const uint8_t *s = pk_stream_bytes(d, k ? FONT[i].num : 6 + 2 * i, &sn);
            snprintf(name, sizeof name, "stream%02d", i);
            if (!s) { fprintf(stderr, "seeds: %s is no stream\n", k ? FONT[i].name : name); g_failed++; continue; }
            if (as != 255) { put(SUB[2 + k], k ? FONT[i].name : name, &as, 1, s, sn); g_written++; }
        }
        pk_drop_document(d);
        pk_drop_context(c);
        free(b);
    }
}

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: seeds <dir>\n"); return 2; }
    snprintf(g_dir, sizeof g_dir, "%s", argv[1]);
    char sub[600];
    mkdir(g_dir, 0755);
    snprintf(sub, sizeof sub, "%s/frame", g_dir);    if (mkdir(sub, 0755) && errno != EEXIST) return 1;
    snprintf(sub, sizeof sub, "%s/framebuf", g_dir); if (mkdir(sub, 0755) && errno != EEXIST) return 1;

    pdf_seeds();
    { static ocw_hello m; FRAME("hello", ocw_encode_hello(&w, &m)); }
    { static ocw_welcome m; FRAME("welcome", ocw_encode_welcome(&w, &m)); }
    { static ocw_reject m; FRAME("reject", ocw_encode_reject(&w, &m)); }
    { static ocw_auth_challenge m; FRAME("auth_challenge", ocw_encode_auth_challenge(&w, V, &m)); }
    { static ocw_auth_begin m; FRAME("auth_begin", ocw_encode_auth_begin(&w, V, &m)); }
    { static ocw_auth_redirect m; FRAME("auth_redirect", ocw_encode_auth_redirect(&w, V, &m)); }
    { static ocw_auth_device_begin m; FRAME("auth_device_begin", ocw_encode_auth_device_begin(&w, V, &m)); }
    { static ocw_auth_device m; FRAME("auth_device", ocw_encode_auth_device(&w, V, &m)); }
    { static ocw_auth_device_poll m; FRAME("auth_device_poll", ocw_encode_auth_device_poll(&w, V, &m)); }
    { static ocw_auth_device_token m; FRAME("auth_device_token", ocw_encode_auth_device_token(&w, V, &m)); }
    { static ocw_auth_continue m; FRAME("auth_continue", ocw_encode_auth_continue(&w, V, &m)); }
    { static ocw_auth m; FRAME("auth", ocw_encode_auth(&w, V, &m)); }
    { static ocw_auth_ok m; FRAME("auth_ok", ocw_encode_auth_ok(&w, V, &m)); }
    { static ocw_workspace_info m; FRAME("workspace_info", ocw_encode_workspace_info(&w, V, &m)); }
    { static ocw_workspace_settings m; FRAME("workspace_settings", ocw_encode_workspace_settings(&w, V, &m)); }
    { static ocw_read_receipts m; FRAME("read_receipts", ocw_encode_read_receipts(&w, V, &m)); }
    { static ocw_workspace_address m; FRAME("workspace_address", ocw_encode_workspace_address(&w, V, &m)); }
    { static ocw_server_build m; FRAME("server_build", ocw_encode_server_build(&w, V, &m)); }
    { static ocw_logout m; FRAME("logout", ocw_encode_logout(&w, V, &m)); }
    { static ocw_send m; FRAME("send", ocw_encode_send(&w, V, &m)); }
    { static ocw_send_ack m; FRAME("send_ack", ocw_encode_send_ack(&w, V, &m)); }
    { static ocw_broadcast m; FRAME("broadcast", ocw_encode_broadcast(&w, V, &m)); }
    { static ocw_client_ack m; FRAME("client_ack", ocw_encode_client_ack(&w, V, &m)); }
    { static ocw_read_cursor m; FRAME("read_cursor", ocw_encode_read_cursor(&w, V, &m)); }
    { static ocw_edit m; FRAME("edit", ocw_encode_edit(&w, V, &m)); }
    { static ocw_delete m; FRAME("delete", ocw_encode_delete(&w, V, &m)); }
    { static ocw_msg_edited m; FRAME("msg_edited", ocw_encode_msg_edited(&w, V, &m)); }
    { static ocw_msg_deleted m; FRAME("msg_deleted", ocw_encode_msg_deleted(&w, V, &m)); }
    { static ocw_react m; FRAME("react", ocw_encode_react(&w, V, &m)); }
    { static ocw_reaction_updated m; FRAME("reaction_updated", ocw_encode_reaction_updated(&w, V, &m)); }
    { static ocw_list_reactions m; FRAME("list_reactions", ocw_encode_list_reactions(&w, V, &m)); }
    { static ocw_pin m; FRAME("pin", ocw_encode_pin(&w, V, &m)); }
    { static ocw_pin_updated m; FRAME("pin_updated", ocw_encode_pin_updated(&w, V, &m)); }
    { static ocw_unfurl m; FRAME("unfurl", ocw_encode_unfurl(&w, V, &m)); }
    { static ocw_forward m; FRAME("forward", ocw_encode_forward(&w, V, &m)); }
    { static ocw_action m; FRAME("action", ocw_encode_action(&w, V, &m)); }
    { static ocw_post_poll m; FRAME("post_poll", ocw_encode_post_poll(&w, V, &m)); }
    { static ocw_vote m; FRAME("vote", ocw_encode_vote(&w, V, &m)); }
    { static ocw_poll_msg m; FRAME("poll", ocw_encode_poll(&w, V, &m)); }
    { static ocw_list_poll_voters m; FRAME("list_poll_voters", ocw_encode_list_poll_voters(&w, V, &m)); }
    { static ocw_edit_poll m; FRAME("edit_poll", ocw_encode_edit_poll(&w, V, &m)); }
    FRAME("poll_voters", ocw_encode_poll_voters(&w, V, 0, NULL, 0));
    FRAME("deactivate_self", ocw_encode_deactivate_self(&w, V));
    { static ocw_get_profile m; FRAME("get_profile", ocw_encode_get_profile(&w, V, &m)); }
    { static ocw_set_collapsed m; FRAME("set_collapsed", ocw_encode_set_collapsed(&w, V, &m)); }
    { static ocw_set_collapsed m; FRAME("collapsed_updated", ocw_encode_collapsed_updated(&w, V, &m)); }
    { static ocw_summarize m; FRAME("summarize", ocw_encode_summarize(&w, V, &m)); }
    { static ocw_summary m; FRAME("summary", ocw_encode_summary(&w, V, &m)); }
    { static ocw_summary_queued m; FRAME("summary_queued", ocw_encode_summary_queued(&w, V, &m)); }
    { static ocw_summary_req m; FRAME("summary_req-summary_cancel", ocw_encode_summary_req(&w, V, OCW_MSG_SUMMARY_CANCEL, &m)); }
    { static ocw_summary_req m; FRAME("summary_req-summary_detach", ocw_encode_summary_req(&w, V, OCW_MSG_SUMMARY_DETACH, &m)); }
    { static ocw_summary_req m; FRAME("summary_req-summary_dismiss", ocw_encode_summary_req(&w, V, OCW_MSG_SUMMARY_DISMISS, &m)); }
    { static ocw_summary_req m; FRAME("summary_req-summary_open", ocw_encode_summary_req(&w, V, OCW_MSG_SUMMARY_OPEN, &m)); }
    { static ocw_summary_ready m; FRAME("summary_ready", ocw_encode_summary_ready(&w, V, &m)); }
    { static ocw_summary_open m; FRAME("summary_open", ocw_encode_summary_open(&w, V, &m)); }
    { static ocw_summary_dismiss m; FRAME("summary_dismiss", ocw_encode_summary_dismiss(&w, V, &m)); }
    { static ocw_attach_media_set m; FRAME("attach_media_set", ocw_encode_attach_media_set(&w, V, &m)); }
    { static ocw_attach_media_ok m; FRAME("attach_media_ok", ocw_encode_attach_media_ok(&w, V, &m)); }
    { static ocw_list_pins m; FRAME("list_pins", ocw_encode_list_pins(&w, V, &m)); }
    { static ocw_pinned_msg m; FRAME("pinned_msg", ocw_encode_pinned_msg(&w, V, &m)); }
    { static ocw_pins m; FRAME("pins", ocw_encode_pins(&w, V, &m)); }
    { static ocw_list_members m; FRAME("list_members", ocw_encode_list_members(&w, V, &m)); }
    { static ocw_member_entry m; FRAME("member_entry", ocw_encode_member_entry(&w, V, &m)); }
    { static ocw_members m; FRAME("members", ocw_encode_members(&w, V, &m)); }
    { static ocw_list_files m; FRAME("list_files", ocw_encode_list_files(&w, V, &m)); }
    { static ocw_file_entry m; FRAME("file_entry", ocw_encode_file_entry(&w, V, &m)); }
    { static ocw_files m; FRAME("files", ocw_encode_files(&w, V, &m)); }
    { static ocw_reactions m; FRAME("reactions", ocw_encode_reactions(&w, V, &m)); }
    { static ocw_send_reply m; FRAME("send_reply", ocw_encode_send_reply(&w, V, &m)); }
    { static ocw_thread_reply m; FRAME("thread_reply", ocw_encode_thread_reply(&w, V, &m)); }
    { static ocw_list_thread m; FRAME("list_thread", ocw_encode_list_thread(&w, V, &m)); }
    { static ocw_thread m; FRAME("thread", ocw_encode_thread(&w, V, &m)); }
    { static ocw_thread_meta m; FRAME("thread_meta", ocw_encode_thread_meta(&w, V, &m)); }
    { static ocw_create_channel m; FRAME("create_channel", ocw_encode_create_channel(&w, V, &m)); }
    { static ocw_update_channel m; FRAME("update_channel", ocw_encode_update_channel(&w, V, &m)); }
    { static ocw_save_item m; FRAME("save_item", ocw_encode_save_item(&w, V, &m)); }
    { static ocw_saved_updated m; FRAME("saved_updated", ocw_encode_saved_updated(&w, V, &m)); }
    FRAME("list_saved", ocw_encode_list_saved(&w, V));
    { static ocw_saved_msg m; FRAME("saved_msg", ocw_encode_saved_msg(&w, V, &m)); }
    { static ocw_saved m; FRAME("saved", ocw_encode_saved(&w, V, &m)); }
    FRAME("list_activity", ocw_encode_list_activity(&w, V, 0));
    { static ocw_activity_entry m; FRAME("activity_entry", ocw_encode_activity_entry(&w, V, &m)); }
    { static ocw_activity m; FRAME("activity", ocw_encode_activity(&w, V, &m)); }
    { static ocw_channel_info m; FRAME("channel_info", ocw_encode_channel_info(&w, V, &m)); }
    { static ocw_mention_unresolved m; FRAME("mention_unresolved", ocw_encode_mention_unresolved(&w, V, &m)); }
    FRAME("list_channels", ocw_encode_list_channels(&w, V));
    FRAME("storage_status_req", ocw_encode_storage_status_req(&w, V));
    { static ocw_channel_list m; FRAME("channel_list", ocw_encode_channel_list(&w, V, &m)); }
    { static ocw_channel_ref m; FRAME("join_channel", ocw_encode_join_channel(&w, V, &m)); }
    { static ocw_channel_ref m; FRAME("leave_channel", ocw_encode_leave_channel(&w, V, &m)); }
    { static ocw_channel_member_op m; FRAME("invite_to_channel", ocw_encode_invite_to_channel(&w, V, &m)); }
    { static ocw_channel_member_op m; FRAME("remove_from_channel", ocw_encode_remove_from_channel(&w, V, &m)); }
    { static ocw_open_dm m; FRAME("open_dm", ocw_encode_open_dm(&w, V, &m)); }
    { static ocw_create_webhook m; FRAME("create_webhook", ocw_encode_create_webhook(&w, V, &m)); }
    { static ocw_webhook_info m; FRAME("webhook_info", ocw_encode_webhook_info(&w, V, &m)); }
    { static ocw_list_webhooks m; FRAME("list_webhooks", ocw_encode_list_webhooks(&w, V, &m)); }
    { static ocw_webhook_list m; FRAME("webhook_list", ocw_encode_webhook_list(&w, V, &m)); }
    { static ocw_delete_webhook m; FRAME("delete_webhook", ocw_encode_delete_webhook(&w, V, &m)); }
    { static ocw_set_webhook_state m; FRAME("set_webhook_state", ocw_encode_set_webhook_state(&w, V, &m)); }
    { static ocw_rotate_webhook m; FRAME("rotate_webhook", ocw_encode_rotate_webhook(&w, V, &m)); }
    { static ocw_set_notify_default m; FRAME("set_notify_default", ocw_encode_set_notify_default(&w, V, &m)); }
    { static ocw_set_avatar m; FRAME("set_avatar", ocw_encode_set_avatar(&w, V, &m)); }
    { static ocw_open_group_dm m; FRAME("open_group_dm", ocw_encode_open_group_dm(&w, V, &m)); }
    FRAME("list_groups", ocw_encode_list_groups(&w, V));
    { static ocw_create_group m; FRAME("create_group", ocw_encode_create_group(&w, V, &m)); }
    { static ocw_update_group m; FRAME("update_group", ocw_encode_update_group(&w, V, &m)); }
    { static ocw_group_ref m; FRAME("delete_group", ocw_encode_delete_group(&w, V, &m)); }
    { static ocw_group_members_op m; FRAME("group_members_op-group_add_members", ocw_encode_group_members_op(&w, V, OCW_MSG_GROUP_ADD_MEMBERS, &m)); }
    { static ocw_group_members_op m; FRAME("group_members_op-group_remove_members", ocw_encode_group_members_op(&w, V, OCW_MSG_GROUP_REMOVE_MEMBERS, &m)); }
    { static ocw_group_info m; FRAME("group_info", ocw_encode_group_info(&w, V, &m)); }
    { static ocw_group_ref m; FRAME("group_deleted", ocw_encode_group_deleted(&w, V, &m)); }
    { static ocw_groups_end m; FRAME("groups_end", ocw_encode_groups_end(&w, V, &m)); }
    { static ocw_channel_group_op m; FRAME("channel_group_op-channel_add_group", ocw_encode_channel_group_op(&w, V, OCW_MSG_CHANNEL_ADD_GROUP, &m)); }
    { static ocw_channel_group_op m; FRAME("channel_group_op-channel_remove_group", ocw_encode_channel_group_op(&w, V, OCW_MSG_CHANNEL_REMOVE_GROUP, &m)); }
    { static ocw_channel_groups m; FRAME("channel_groups", ocw_encode_channel_groups(&w, V, &m)); }
    { static ocw_channel_via_group m; FRAME("channel_via_group", ocw_encode_channel_via_group(&w, V, &m)); }
    { static ocw_mention_unresolved_more m; FRAME("mention_unresolved_more", ocw_encode_mention_unresolved_more(&w, V, &m)); }
    { static ocw_alerts_summary m; FRAME("alerts_summary", ocw_encode_alerts_summary(&w, V, &m)); }
    { static ocw_restore m; FRAME("restore", ocw_encode_restore(&w, V, &m)); }
    { static ocw_broadcast m; FRAME("msg_restored", ocw_encode_msg_restored(&w, V, &m)); }
    FRAME("alerts_list", ocw_encode_alerts_list(&w, V));
    { static ocw_alerts m; FRAME("alerts", ocw_encode_alerts(&w, V, &m)); }
    { static ocw_alert_ack m; FRAME("alert_ack", ocw_encode_alert_ack(&w, V, &m)); }
    { static ocw_add_emoji m; FRAME("add_emoji", ocw_encode_add_emoji(&w, V, &m)); }
    { static ocw_delete_emoji m; FRAME("delete_emoji", ocw_encode_delete_emoji(&w, V, &m)); }
    FRAME("list_emoji", ocw_encode_list_emoji(&w, V));
    { static ocw_emoji_list m; FRAME("emoji_list", ocw_encode_emoji_list(&w, V, &m)); }
    FRAME("list_sessions", ocw_encode_list_sessions(&w, V));
    FRAME("mark_all_read", ocw_encode_mark_all_read(&w, V));
    { static ocw_get_channel_description m; FRAME("get_channel_description", ocw_encode_get_channel_description(&w, V, &m)); }
    { static ocw_channel_description m; FRAME("channel_description", ocw_encode_channel_description(&w, V, &m)); }
    { static ocw_session_list m; FRAME("session_list", ocw_encode_session_list(&w, V, &m)); }
    FRAME("list_file_channels", ocw_encode_list_file_channels(&w, V));
    { static ocw_file_channels m; FRAME("file_channels", ocw_encode_file_channels(&w, V, &m)); }
    { static ocw_set_status m; FRAME("set_status", ocw_encode_set_status(&w, V, &m)); }
    { static ocw_set_profile m; FRAME("set_profile", ocw_encode_set_profile(&w, V, &m)); }
    { static ocw_profile_info m; FRAME("profile_info", ocw_encode_profile_info(&w, V, &m)); }
    { static ocw_set_mute m; FRAME("set_mute", ocw_encode_set_mute(&w, V, &m)); }
    { static ocw_set_read_cursor m; FRAME("set_read_cursor", ocw_encode_set_read_cursor(&w, V, &m)); }
    FRAME("list_invites", ocw_encode_list_invites(&w, V));
    { static ocw_invite_list m; FRAME("invite_list", ocw_encode_invite_list(&w, V, &m)); }
    { static ocw_revoke_invite m; FRAME("revoke_invite", ocw_encode_revoke_invite(&w, V, &m)); }
    { static ocw_revoke_invite m; FRAME("invite_revoked", ocw_encode_invite_revoked(&w, V, &m)); }
    { static ocw_webhook_deleted m; FRAME("webhook_deleted", ocw_encode_webhook_deleted(&w, V, &m)); }
    { static ocw_set_presence m; FRAME("set_presence", ocw_encode_set_presence(&w, V, &m)); }
    { static ocw_presence_update m; FRAME("presence_update", ocw_encode_presence_update(&w, V, &m)); }
    { static ocw_typing m; FRAME("typing", ocw_encode_typing(&w, V, &m)); }
    { static ocw_typing_update m; FRAME("typing_update", ocw_encode_typing_update(&w, V, &m)); }
    { static ocw_set_notify_pref m; FRAME("set_notify_pref", ocw_encode_set_notify_pref(&w, V, &m)); }
    { static ocw_set_tz_offset m; FRAME("set_tz_offset", ocw_encode_set_tz_offset(&w, V, &m)); }
    { static ocw_set_snooze m; FRAME("set_snooze", ocw_encode_set_snooze(&w, V, &m)); }
    { static ocw_snooze m; FRAME("snooze", ocw_encode_snooze(&w, V, &m)); }
    { static ocw_schedule m; FRAME("set_schedule", ocw_encode_set_schedule(&w, V, &m)); }
    { static ocw_schedule m; FRAME("schedule", ocw_encode_schedule(&w, V, &m)); }
    { static ocw_set_keywords m; FRAME("set_keywords", ocw_encode_set_keywords(&w, V, &m)); }
    { static ocw_set_priority m; FRAME("set_priority", ocw_encode_set_priority(&w, V, &m)); }
    { static ocw_alert_prefs m; FRAME("alert_prefs", ocw_encode_alert_prefs(&w, V, &m)); }
    { static ocw_list_threads m; FRAME("list_threads", ocw_encode_list_threads(&w, V, &m)); }
    { static ocw_thread_summary m; FRAME("thread_summary", ocw_encode_thread_summary(&w, V, &m)); }
    { static ocw_threads m; FRAME("threads", ocw_encode_threads(&w, V, &m)); }
    { static ocw_set_thread_follow m; FRAME("set_thread_follow", ocw_encode_set_thread_follow(&w, V, &m)); }
    { static ocw_mark_thread_read m; FRAME("mark_thread_read", ocw_encode_mark_thread_read(&w, V, &m)); }
    { static ocw_register_device_token m; FRAME("register_device_token", ocw_encode_register_device_token(&w, V, &m)); }
    FRAME("unregister_device_token", ocw_encode_unregister_device_token(&w, V, ocw_slice_str("token")));
    { static ocw_device_token_ack m; FRAME("device_token_ack", ocw_encode_device_token_ack(&w, V, &m)); }
    FRAME("list_notify_prefs", ocw_encode_list_notify_prefs(&w, V));
    { static ocw_notify_prefs m; FRAME("notify_prefs", ocw_encode_notify_prefs(&w, V, &m)); }
    { static ocw_schedule_message m; FRAME("schedule_message", ocw_encode_schedule_message(&w, V, &m)); }
    FRAME("list_scheduled", ocw_encode_list_scheduled(&w, V));
    { static ocw_cancel_scheduled m; FRAME("cancel_scheduled", ocw_encode_cancel_scheduled(&w, V, &m)); }
    { static ocw_update_scheduled m; FRAME("update_scheduled", ocw_encode_update_scheduled(&w, V, &m)); }
    { static ocw_scheduled m; FRAME("scheduled", ocw_encode_scheduled(&w, V, &m)); }
    { static ocw_scheduled_list m; FRAME("scheduled_list", ocw_encode_scheduled_list(&w, V, &m)); }
    { static ocw_set_draft m; FRAME("set_draft", ocw_encode_set_draft(&w, V, &m)); }
    FRAME("list_drafts", ocw_encode_list_drafts(&w, V));
    { static ocw_draft m; FRAME("draft", ocw_encode_draft(&w, V, &m)); }
    { static ocw_drafts m; FRAME("drafts", ocw_encode_drafts(&w, V, &m)); }
    { static ocw_set_client_setting m; FRAME("set_client_setting", ocw_encode_set_client_setting(&w, V, &m)); }
    { static ocw_list_client_settings m; FRAME("list_client_settings", ocw_encode_list_client_settings(&w, V, &m)); }
    { static ocw_audit_query m; FRAME("audit_query", ocw_encode_audit_query(&w, V, &m)); }
    { static ocw_audit_page m; FRAME("audit_page", ocw_encode_audit_page(&w, V, &m)); }
    { static ocw_storage_status m; FRAME("storage_status", ocw_encode_storage_status(&w, V, &m)); }
    { static ocw_client_settings m; FRAME("client_settings", ocw_encode_client_settings(&w, V, &m)); }
    { static ocw_call_join m; FRAME("call_join", ocw_encode_call_join(&w, V, &m)); }
    { static ocw_call_start m; FRAME("call_start", ocw_encode_call_start(&w, V, &m)); }
    { static ocw_call_subject m; FRAME("call_subject", ocw_encode_call_subject(&w, V, &m)); }
    { static ocw_call_history m; FRAME("call_history", ocw_encode_call_history(&w, V, &m)); }
    { static ocw_call_history_page m; FRAME("call_history_page", ocw_encode_call_history_page(&w, V, &m)); }
    { static ocw_call_detail m; FRAME("call_detail", ocw_encode_call_detail(&w, V, &m)); }
    { static ocw_call_page m; FRAME("call_page", ocw_encode_call_page(&w, V, &m)); }
    { static ocw_call_delete m; FRAME("call_delete", ocw_encode_call_delete(&w, V, OCW_MSG_CALL_DELETE, &m)); }
    { static ocw_call_record m; FRAME("call_record", ocw_encode_call_record(&w, V, &m)); }
    { static ocw_call_leave m; FRAME("call_leave", ocw_encode_call_leave(&w, V, &m)); }
    { static ocw_call_joined m; FRAME("call_joined", ocw_encode_call_joined(&w, V, &m)); }
    { static ocw_call_roster m; FRAME("call_roster", ocw_encode_call_roster(&w, V, &m)); }
    { static ocw_call_invite m; FRAME("call_invite", ocw_encode_call_invite(&w, V, &m)); }
    { static ocw_call_decline m; FRAME("call_decline", ocw_encode_call_decline(&w, V, &m)); }
    { static ocw_call_end m; FRAME("call_end", ocw_encode_call_end(&w, V, &m)); }
    { static ocw_call_state m; FRAME("call_state", ocw_encode_call_state(&w, V, &m)); }
    { static ocw_call_key m; FRAME("call_key", ocw_encode_call_key(&w, V, &m)); }
    { static ocw_call_key_for m; FRAME("call_key_for", ocw_encode_call_key_for(&w, V, &m)); }
    { static ocw_pdm_open m; FRAME("pdm_open", ocw_encode_pdm_open(&w, V, &m)); }
    { static ocw_pdm_opened m; FRAME("pdm_opened", ocw_encode_pdm_opened(&w, V, &m)); }
    { static ocw_pdm_invite m; FRAME("pdm_invite", ocw_encode_pdm_invite(&w, V, &m)); }
    { static ocw_pdm_hs m; FRAME("pdm_hs-pdm_hs", ocw_encode_pdm_hs(&w, V, OCW_MSG_PDM_HS, &m)); }
    { static ocw_pdm_hs m; FRAME("pdm_hs-pdm_hs_for", ocw_encode_pdm_hs(&w, V, OCW_MSG_PDM_HS_FOR, &m)); }
    { static ocw_pdm_msg m; FRAME("pdm_msg-pdm_msg", ocw_encode_pdm_msg(&w, V, OCW_MSG_PDM_MSG, &m)); }
    { static ocw_pdm_msg m; FRAME("pdm_msg-pdm_send", ocw_encode_pdm_msg(&w, V, OCW_MSG_PDM_SEND, &m)); }
    { static ocw_pdm_end m; FRAME("pdm_end", ocw_encode_pdm_end(&w, V, &m)); }
    { static ocw_call_share m; FRAME("call_share", ocw_encode_call_share(&w, V, &m)); }
    { static ocw_call_media_pkt m; FRAME("call_media_up", ocw_encode_call_media_up(&w, V, &m)); }
    { static ocw_call_media_pkt m; FRAME("call_media_down", ocw_encode_call_media_down(&w, V, &m)); }
    { static ocw_call_camera m; FRAME("call_camera", ocw_encode_call_camera(&w, V, &m)); }
    { static ocw_call_video_sub m; FRAME("call_video_sub", ocw_encode_call_video_sub(&w, V, &m)); }
    { static ocw_upload_begin m; FRAME("upload_begin", ocw_encode_upload_begin(&w, V, &m)); }
    { static ocw_upload_ready m; FRAME("upload_ready", ocw_encode_upload_ready(&w, V, &m)); }
    { static ocw_upload_chunk m; FRAME("upload_chunk", ocw_encode_upload_chunk(&w, V, &m)); }
    { static ocw_upload_ack m; FRAME("upload_ack", ocw_encode_upload_ack(&w, V, &m)); }
    { static ocw_upload_end m; FRAME("upload_end", ocw_encode_upload_end(&w, V, &m)); }
    { static ocw_upload_ok m; FRAME("upload_ok", ocw_encode_upload_ok(&w, V, &m)); }
    { static ocw_tts_info m; FRAME("tts_info", ocw_encode_tts_info(&w, V, &m)); }
    { static ocw_audio_get m; FRAME("audio_get", ocw_encode_audio_get(&w, V, &m)); }
    { static ocw_audio_info m; FRAME("audio_info", ocw_encode_audio_info(&w, V, &m)); }
    { static ocw_audio_chunk m; FRAME("audio_chunk", ocw_encode_audio_chunk(&w, V, &m)); }
    { static ocw_audio_end m; FRAME("audio_end", ocw_encode_audio_end(&w, V, &m)); }
    { static ocw_capabilities m; FRAME("capabilities", ocw_encode_capabilities(&w, V, &m)); }
    { static ocw_voice_preview_get m; FRAME("voice_preview_get", ocw_encode_voice_preview_get(&w, V, &m)); }
    { static ocw_stt_info m; FRAME("stt_info", ocw_encode_stt_info(&w, V, &m)); }
    { static ocw_stt_begin m; FRAME("stt_begin", ocw_encode_stt_begin(&w, V, &m)); }
    { static ocw_stt_chunk m; FRAME("stt_chunk", ocw_encode_stt_chunk(&w, V, &m)); }
    { static ocw_stt_end m; FRAME("stt_end", ocw_encode_stt_end(&w, V, &m)); }
    { static ocw_stt_text m; FRAME("stt_text", ocw_encode_stt_text(&w, V, &m)); }
    { static ocw_download_begin m; FRAME("download_begin", ocw_encode_download_begin(&w, V, &m)); }
    { static ocw_download_info m; FRAME("download_info", ocw_encode_download_info(&w, V, &m)); }
    { static ocw_download_chunk m; FRAME("download_chunk", ocw_encode_download_chunk(&w, V, &m)); }
    { static ocw_download_end m; FRAME("download_end", ocw_encode_download_end(&w, V, &m)); }
    { static ocw_transfer_cancel m; FRAME("transfer_cancel", ocw_encode_transfer_cancel(&w, V, &m)); }
    FRAME("list_users", ocw_encode_list_users(&w, V));
    { static ocw_user_list m; FRAME("user_list", ocw_encode_user_list(&w, V, &m)); }
    { static ocw_set_role m; FRAME("set_role", ocw_encode_set_role(&w, V, &m)); }
    { static ocw_invite_user m; FRAME("invite_user", ocw_encode_invite_user(&w, V, &m)); }
    { static ocw_remove_user m; FRAME("remove_user", ocw_encode_remove_user(&w, V, &m)); }
    { static ocw_reset_credential m; FRAME("reset_credential", ocw_encode_reset_credential(&w, V, &m)); }
    { static ocw_credential_reset m; FRAME("credential_reset", ocw_encode_credential_reset(&w, V, &m)); }
    { static ocw_enable_user m; FRAME("enable_user", ocw_encode_enable_user(&w, V, &m)); }
    { static ocw_revoke_session m; FRAME("revoke_session", ocw_encode_revoke_session(&w, V, &m)); }
    { static ocw_set_email m; FRAME("set_email", ocw_encode_set_email(&w, V, &m)); }
    { static ocw_user_updated m; FRAME("user_updated", ocw_encode_user_updated(&w, V, &m)); }
    { static ocw_invite_created m; FRAME("invite_created", ocw_encode_invite_created(&w, V, &m)); }
    { static ocw_set_display_name m; FRAME("set_display_name", ocw_encode_set_display_name(&w, V, &m)); }
    { static ocw_profile_updated m; FRAME("profile_updated", ocw_encode_profile_updated(&w, V, &m)); }
    { static ocw_search m; FRAME("search", ocw_encode_search(&w, V, &m)); }
    { static ocw_search_results m; FRAME("search_results", ocw_encode_search_results(&w, V, &m)); }
    { static ocw_backfill_request m; FRAME("backfill_request", ocw_encode_backfill_request(&w, V, &m)); }
    { static ocw_history_request m; FRAME("history_request", ocw_encode_history_request(&w, V, &m)); }
    { static ocw_history_around m; FRAME("history_around", ocw_encode_history_around(&w, V, &m)); }
    { static ocw_backfill_done m; FRAME("backfill_done", ocw_encode_backfill_done(&w, V, &m)); }
    { static ocw_create_agent m; FRAME("create_agent", ocw_encode_create_agent(&w, V, &m)); }
    { static ocw_agent_token m; FRAME("agent_token", ocw_encode_agent_token(&w, V, &m)); }
    { static ocw_remove_agent m; FRAME("remove_agent", ocw_encode_remove_agent(&w, V, &m)); }
    { static ocw_mint_agent_token m; FRAME("mint_agent_token", ocw_encode_mint_agent_token(&w, V, &m)); }
    { static ocw_list_agent_tokens m; FRAME("list_agent_tokens", ocw_encode_list_agent_tokens(&w, V, &m)); }
    { static ocw_agent_token_list m; FRAME("agent_token_list", ocw_encode_agent_token_list(&w, V, &m)); }
    { static ocw_revoke_agent_token m; FRAME("revoke_agent_token", ocw_encode_revoke_agent_token(&w, V, &m)); }
    { static ocw_connection_code m; FRAME("connection_code", ocw_encode_connection_code(&w, V, &m)); }
    { static ocw_connection_request m; FRAME("connection_request", ocw_encode_connection_request(&w, V, &m)); }
    { static ocw_connection_decide m; FRAME("connection_decide", ocw_encode_connection_decide(&w, V, &m)); }
    { static ocw_connection_decided m; FRAME("connection_decided", ocw_encode_connection_decided(&w, V, &m)); }
    { static ocw_list_connections m; FRAME("list_connections", ocw_encode_list_connections(&w, V, &m)); }
    { static ocw_connection_list m; FRAME("connection_list", ocw_encode_connection_list(&w, V, &m)); }
    { static ocw_revoke_connection m; FRAME("revoke_connection", ocw_encode_revoke_connection(&w, V, &m)); }
    { static ocw_create_outgoing_webhook m; FRAME("create_outgoing_webhook", ocw_encode_create_outgoing_webhook(&w, V, &m)); }
    { static ocw_outgoing_webhook_secret m; FRAME("outgoing_webhook_secret", ocw_encode_outgoing_webhook_secret(&w, V, &m)); }
    { static ocw_release_notes_get m = { { (const uint8_t *)"0eb632b", 7 } }; FRAME("release_notes_get", ocw_encode_release_notes_get(&w, V, &m)); }
    { static ocw_release_notes m; FRAME("release_notes", ocw_encode_release_notes(&w, V, &m)); }
    FRAME("list_outgoing_webhooks", ocw_encode_list_outgoing_webhooks(&w, V));
    { static ocw_outgoing_webhook_list m; FRAME("outgoing_webhook_list", ocw_encode_outgoing_webhook_list(&w, V, &m)); }
    { static ocw_set_outgoing_webhook m; FRAME("set_outgoing_webhook", ocw_encode_set_outgoing_webhook(&w, V, &m)); }
    { static ocw_delete_outgoing_webhook m; FRAME("delete_outgoing_webhook", ocw_encode_delete_outgoing_webhook(&w, V, &m)); }
    { static ocw_error m; FRAME("error", ocw_encode_error(&w, V, &m)); }

    static const uint16_t one[] = { 1 }, small[] = { 3, 7, 64 }, whole[] = { 16384 }, mixed[] = { 9, 4096, 2, 300 };
    stream("bytewise", one, 1, 0, 600);
    stream("small", small, 3, 0, 4000);
    stream("whole", whole, 1, 0, g_stream_len);
    stream("mixed", mixed, 4, 200, 8000);
    preauth_seeds();
    session_seeds();
    noise_seeds();
    ratchet_seeds();
    sframe_seeds();
    hpke_seeds();
    seed_images();
    printf("seeds: %d frames, 4 streams, into %s\n", g_written, g_dir);
    return g_failed ? 1 : 0;
}
