/* The proof of concept for in-workspace apps in WebAssembly
 * (docs/details/APPS.md §10): an app in C, with no libc, built by the
 * Emscripten clang the build already fetches (tools/make/tests.mk). Its
 * command, /ping, is answered "Pong from WebAssembly", and the app's bot posts
 * "Hello from WebAssembly" in the channel it was used in. The nightly admin
 * suite installs it from a signed package and runs the command. */

#define IMPORT(n) __attribute__((import_module("openchime"), import_name(n)))
#define EXPORT(n) __attribute__((export_name(n)))

/* The daemon's one door: a method and its JSON arguments; the answer's length,
 * or minus the refusal's, which result() then copies out. */
IMPORT("call") int oc_call(const char *method, int method_len, const char *args, int args_len);
IMPORT("result") int oc_result(char *dst, int cap);

static unsigned char g_in[16384];
static char g_args[512];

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

static int put(char *d, int at, const char *s) { while (*s) d[at++] = *s++; return at; }

/* oc_dispatch's answer: where it is in memory, and how long. */
static long long answer(const char *p) {
    return ((long long)(unsigned long)p << 32) | (unsigned)len_of(p);
}

EXPORT("oc_dispatch") long long oc_dispatch(const char *in, int n) {
    char channel[64];
    if (!starts(in, n, "{\"type\":\"slash_commands\"") || field(in, n, "channel_id", channel, sizeof channel) <= 0)
        return answer("");
    int k = put(g_args, 0, "{\"method\":\"chat.postMessage\",\"args\":{\"channel\":\"");
    k = put(g_args, k, channel);
    k = put(g_args, k, "\",\"text\":\"Hello from WebAssembly\"}}");
    (void)oc_call("api", 3, g_args, k);
    return answer("{\"text\":\"Pong from WebAssembly\"}");
}
