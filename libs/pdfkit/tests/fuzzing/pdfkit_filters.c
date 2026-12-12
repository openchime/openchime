/* Harness: pdfkit's filters (libs/pdfkit/src/pk/pdfkit.filter.c and the decoders beside it). The first
 * byte says which, with what parameters; the rest is the stream. */

#include "pdfkit_fuzz.h"
#include "pk/pdfkit.priv.h"

static const char PDF[] = "%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj 2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj 3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 9 9]>>endobj trailer<</Root 1 0 R>>";
static const char *const HOW[] = {
    "<</Filter/FlateDecode>>", "<</Filter/LZWDecode>>", "<</Filter/LZWDecode/DecodeParms<</EarlyChange 0>>>>", "<</Filter/ASCIIHexDecode>>", "<</Filter/ASCII85Decode>>", "<</Filter/RunLengthDecode>>",
    "<</Filter/FlateDecode/DecodeParms<</Predictor 15/Colors 3/Columns 48>>>>", "<</Filter/FlateDecode/DecodeParms<</Predictor 2/Colors 3/Columns 48>>>>", "<</Filter/FlateDecode/DecodeParms<</Predictor 2/Colors 1/BitsPerComponent 16/Columns 4>>>>",
    "<</Filter/CCITTFaxDecode/DecodeParms<</K -1/Columns 48/Rows 48>>>>", "<</Filter/CCITTFaxDecode/DecodeParms<</K 0/Columns 48/Rows 48/EndOfLine true>>>>", "<</Filter/CCITTFaxDecode/DecodeParms<</K 4/Columns 48/EncodedByteAlign true>>>>",
    "<</Width 48/Height 48/Filter/JBIG2Decode>>", "<</Filter/JPXDecode>>", "<</Filter/DCTDecode>>",
};

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t len) {
    uint64_t n;
    pk_err e = PK_OK;
    if (!len) return 0;
    const char *how = HOW[data[0] % (sizeof HOW / sizeof HOW[0])];
    pk_context *c = pk_fuzz_context(&n, 200);
    pk_document *d = pk_open_document(c, (const uint8_t *)PDF, sizeof PDF - 1, NULL, &e);
    if (!d) abort();
    pk_arena a = { c, NULL };
    pk_lex l = { (const uint8_t *)how, (const uint8_t *)how + strlen(how), d, &a, 0, 0, 0, 0 };
    pk_obj *dict = pk_parse(&l);
    if (!dict) abort();
    pk_imginfo i = { .w = 48, .h = 48 };
    size_t got = 0;
    uint8_t *o = pk_run_filters(d, dict, data + 1, len - 1, 0, &got, &i);
    if (o && i.n && got < (size_t)i.w * (size_t)i.h * (size_t)i.n) abort();        /* a picture is as large as it says */
    pk_free(c, i.alpha);
    pk_free(c, o);
    pk_arena_drop(&a);
    pk_drop_document(d);
    pk_fuzz_done(c, "pdfkit_filters");
    return 0;
}
