/* The proof of concept for in-workspace apps in WebAssembly
 * (docs/details/APPS.md §10): an app in C, with no libc, built by the
 * Emscripten clang the build already fetches (tools/make/tests.mk). Its
 * command, /ping, is answered "Pong from WebAssembly", and the app's bot posts
 * "Hello from WebAssembly" in the channel it was used in. Its /board posts
 * Block Kit's newer blocks (a layout holding a container and a data table,
 * feedback buttons, a task card), and a press on any of them is said back in
 * the channel: "WebAssembly pressed <action_id> <block_id> <value>". The
 * nightly admin suite installs it from a signed package and runs /ping; the
 * apps suite runs /board and presses its controls in the desktop client. */

#define IMPORT(n) __attribute__((import_module("openchime"), import_name(n)))
#define EXPORT(n) __attribute__((export_name(n)))

/* The daemon's one door: a method and its JSON arguments; the answer's length,
 * or minus the refusal's, which result() then copies out. */
IMPORT("call") int oc_call(const char *method, int method_len, const char *args, int args_len);
IMPORT("result") int oc_result(char *dst, int cap);

static unsigned char g_in[16384];
static char g_args[4096];

/* /board's blocks. */
static const char BOARD[] = "[{\"type\":\"layout\",\"block_id\":\"wl\",\"label\":\"Build board\",\"is_label_visible\":true,\"rows\":[{\"items\":[{\"block\":{\"type\":\"container\",\"block_id\":\"wbox\",\"title\":{\"type\":\"plain_text\",\"text\":\"Build 7\"},\"is_collapsible\":true,\"child_blocks\":[{\"type\":\"section\",\"text\":{\"type\":\"mrkdwn\",\"text\":\"Compiled to *WebAssembly*\"}},{\"type\":\"actions\",\"block_id\":\"wact\",\"elements\":[{\"type\":\"button\",\"action_id\":\"w_ship\",\"value\":\"ship\",\"text\":{\"type\":\"plain_text\",\"text\":\"Ship\"}}]}]}},{\"block\":{\"type\":\"data_table\",\"block_id\":\"wtbl\",\"caption\":\"Targets\",\"rows\":[[{\"type\":\"raw_text\",\"text\":\"Target\"},{\"type\":\"raw_text\",\"text\":\"Size\"}],[{\"type\":\"raw_text\",\"text\":\"wasm32\"},{\"type\":\"raw_number\",\"value\":48,\"text\":\"48\"}]]}}]}]},{\"type\":\"context_actions\",\"block_id\":\"wfb\",\"elements\":[{\"type\":\"feedback_buttons\",\"action_id\":\"w_rate\",\"positive_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Helpful\"},\"value\":\"up\"},\"negative_button\":{\"text\":{\"type\":\"plain_text\",\"text\":\"Not helpful\"},\"value\":\"down\"}}]},{\"type\":\"task_card\",\"block_id\":\"wtc\",\"task_id\":\"t1\",\"title\":\"Link\",\"status\":\"complete\",\"details\":{\"type\":\"rich_text\",\"elements\":[{\"type\":\"rich_text_section\",\"elements\":[{\"type\":\"text\",\"text\":\"48 kB module\"}]}]}}]";

/* Room for a run's input, which the daemon writes there. */
EXPORT("oc_alloc") unsigned char *oc_alloc(int n) {
    return n >= 0 && (unsigned)n <= sizeof g_in ? g_in : 0;
}

static int len_of(const char *s) { int n = 0; while (s[n]) n++; return n; }

static int starts(const char *a, int an, const char *b) {
    int bn = len_of(b);
    if (an < bn) return 0;
    for (int i = 0; i < bn; i++) if (a[i] != b[i]) return 0;
    return 1;
}

/* The text value of "key" in `s`, copied to `out`: its length, or -1. */
static int field(const char *s, int n, const char *key, char *out, int cap) {
    int kn = len_of(key);
    for (int i = 0; i + kn + 3 < n; i++) {
        if (s[i] != '"' || !starts(s + i + 1, n - i - 1, key) || s[i + 1 + kn] != '"') continue;
        int j = i + kn + 2;
        while (j < n && (s[j] == ':' || s[j] == ' ')) j++;
        if (j >= n || s[j] != '"') continue;
        int k = 0;
        for (j++; j < n && s[j] != '"' && s[j] != '\\' && k < cap - 1; j++) out[k++] = s[j];
        out[k] = 0;
        return k;
    }
    return -1;
}

/* Whether `b` is somewhere in `a`. */
static int holds(const char *a, int an, const char *b) {
    for (int i = 0; i < an; i++) if (starts(a + i, an - i, b)) return 1;
    return 0;
}

static int put(char *d, int at, const char *s) { while (*s) d[at++] = *s++; return at; }

/* oc_dispatch's answer: where it is in memory, and how long. */
static long long answer(const char *p) {
    return ((long long)(unsigned long)p << 32) | (unsigned)len_of(p);
}

/* A press: said back where it was pressed. The first action_id, block_id and
 * value are the action's, which comes before the message it was pressed in. */
static long long pressed(const char *in, int n) {
    char channel[64], aid[64], bid[64], value[64];
    if (field(in, n, "channel_id", channel, sizeof channel) <= 0 || field(in, n, "action_id", aid, sizeof aid) <= 0 ||
        field(in, n, "block_id", bid, sizeof bid) <= 0 || field(in, n, "value", value, sizeof value) < 0)
        return answer("");
    int k = put(g_args, 0, "{\"method\":\"chat.postMessage\",\"args\":{\"channel\":\"");
    k = put(g_args, k, channel);
    k = put(g_args, k, "\",\"text\":\"WebAssembly pressed ");
    k = put(g_args, k, aid);
    k = put(g_args, k, " ");
    k = put(g_args, k, bid);
    k = put(g_args, k, " ");
    k = put(g_args, k, value);
    k = put(g_args, k, "\"}}");
    (void)oc_call("api", 3, g_args, k);
    return answer("");
}

EXPORT("oc_dispatch") long long oc_dispatch(const char *in, int n) {
    char channel[64], command[32];
    /* A run is {"type": what it is, "body": its payload}. */
    if (starts(in, n, "{\"type\":\"interactive\"") && holds(in, n, "\"type\":\"block_actions\"")) return pressed(in, n);
    if (!starts(in, n, "{\"type\":\"slash_commands\"") || field(in, n, "channel_id", channel, sizeof channel) <= 0)
        return answer("");
    if (field(in, n, "command", command, sizeof command) > 0 && starts(command, len_of(command), "/board")) {
        int k = put(g_args, 0, "{\"method\":\"chat.postMessage\",\"args\":{\"channel\":\"");
        k = put(g_args, k, channel);
        k = put(g_args, k, "\",\"text\":\"Build board\",\"blocks\":");
        k = put(g_args, k, BOARD);
        k = put(g_args, k, "}}");
        (void)oc_call("api", 3, g_args, k);
        return answer("");
    }
    int k = put(g_args, 0, "{\"method\":\"chat.postMessage\",\"args\":{\"channel\":\"");
    k = put(g_args, k, channel);
    k = put(g_args, k, "\",\"text\":\"Hello from WebAssembly\"}}");
    (void)oc_call("api", 3, g_args, k);
    return answer("{\"text\":\"Pong from WebAssembly\"}");
}
