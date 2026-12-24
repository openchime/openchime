/* Harness: the HTTP API's request reader (libs/openchimed/src/ocd/webapi.c),
 * which reads what any caller sends before its token is checked. The first
 * byte says the body's form (bit 0 JSON, bit 1 a form); the rest is a query,
 * a newline, and the body. Every argument read is named, its value ends at
 * its length, a name read twice answers its first value; and the same bytes
 * read as a ts, an id and a cursor stay within their contracts, a ts and a
 * cursor reading back what was written. */

#include "fuzz.h"
#include "ocd/webapi.h"

#include <string.h>

#define H "webapi"

int oc_fuzz_webapi(const uint8_t *data, size_t len) {
    if (!len) return 0;
    int is_json = data[0] & 1, is_form = (data[0] >> 1) & 1;
    const char *rest = (const char *)data + 1;
    size_t rlen = len - 1;
    const char *nl = memchr(rest, '\n', rlen);
    size_t qlen = nl ? (size_t)(nl - rest) : rlen;
    const char *body = nl ? nl + 1 : NULL;
    size_t blen = nl ? rlen - qlen - 1 : 0;

    ocd_webapi_args a;
    if (ocd_webapi_args_read(qlen ? rest : NULL, qlen, body, blen, is_json, is_form, &a) == 0) {
        if (a.n > OCD_WEBAPI_ARGS_MAX) OC_FUZZ_BROKEN(H, "more arguments than the most read");
        for (size_t i = 0; i < a.n; i++) {
            if (!a.a[i].name || !a.a[i].value) OC_FUZZ_BROKEN(H, "an argument with no name or no value");
            if (a.a[i].value[a.a[i].value_len] != '\0') OC_FUZZ_BROKEN(H, "a value not ended at its length");
            size_t gl = 0;
            const char *g = ocd_webapi_get(&a, a.a[i].name, &gl);
            size_t first = 0;
            while (strcmp(a.a[first].name, a.a[i].name) != 0) first++;
            if (g != a.a[first].value || gl != a.a[first].value_len) OC_FUZZ_BROKEN(H, "a name read twice that is not its first");
            uint64_t v = 0;
            int r = ocd_webapi_arg_u64(&a, a.a[i].name, &v);
            if (r < -1 || r > 1) OC_FUZZ_BROKEN(H, "a number read outside its answers");
            (void)ocd_webapi_arg_bool(&a, a.a[i].name, 0);
            (void)ocd_webapi_arg_id(&a, a.a[i].name, 'C', &v);
        }
    }
    ocd_webapi_args_free(&a);   /* either way, as webapi.h says */

    uint64_t sec = 0, frac = 0, id = 0;
    int digits = 0;
    if (ocd_webapi_ts_parse(rest, rlen, &sec, &frac, &digits) == 0 && (digits < 0 || digits > 20))
        OC_FUZZ_BROKEN(H, "a ts read with more fraction digits than it may have");
    static const char kinds[] = "UCSF";
    for (int k = 0; k < 4; k++)
        if (ocd_webapi_id(rest, rlen, kinds[k], &id) == 0 && id == 0) OC_FUZZ_BROKEN(H, "an id read as 0");

    /* What the bytes name, written and read back. */
    uint64_t x = 0, y = 0;
    for (size_t i = 0; i < rlen && i < 16; i++) {
        uint64_t *v = i < 8 ? &x : &y;
        *v = (*v << 8) | (uint8_t)rest[i];
    }
    char ts[OCD_WEBAPI_TS_MAX];
    uint64_t created = x % 4102444800000ull, mid = y ? y : 1;
    size_t tn = ocd_webapi_ts(ts, created, mid);
    if (!tn || tn >= sizeof ts) OC_FUZZ_BROKEN(H, "a ts not written");
    if (ocd_webapi_ts_parse(ts, tn, &sec, &frac, &digits) != 0 || !ocd_webapi_ts_names(sec, frac, digits, mid, created))
        OC_FUZZ_BROKEN(H, "a ts written that does not name its message");
    char cur[OCD_WEBAPI_CURSOR_MAX];
    size_t cn = ocd_webapi_cursor(cur, 'h', x, y);
    uint64_t ra = 0, rb = 0;
    if (!cn || ocd_webapi_cursor_read(cur, cn, 'h', &ra, &rb) != 0 || ra != x || rb != y)
        OC_FUZZ_BROKEN(H, "a cursor written that does not read back");
    (void)ocd_webapi_cursor_read(rest, rlen, 'h', &ra, &rb);
    double rank = 0;
    (void)ocd_webapi_cursor_rank_read(rest, rlen, &rank, &id);
    return 0;
}

/* The libFuzzer entry point: this harness, over one input. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { return oc_fuzz_webapi(data, size); }
