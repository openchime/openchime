# pdfkit — the PDF renderer

`pdfkit` (`libs/pdfkit/`, namespace `pk`) opens a PDF and draws its pages to pixels, in C,
for files that nobody vouches for (ARCH-143). It is a self-contained library: it depends on
no other submodule, and on miniz, libjpeg-turbo, Mbed TLS and the fonts of §6 in
[VENDORS.md](./VENDORS.md). The daemon draws PDFs' previews and
pages with it ([IMAGE-PREVIEWS.md](./IMAGE-PREVIEWS.md) §3).

## 1. Its interface

`pk/pdfkit.h` is the whole of it, in the shape and the names of MuPDF's: a **context** holds
the allocator, the bounds and the last error; a **document** is opened from bytes, with a
password or without; a **page** has bounds and is run through a **device**. There are two
devices: one draws into an RGBA pixmap, the other writes down what is drawn (a **display
list**), to be drawn again at any size. What fails returns a code; nothing jumps.

```c
pk_context *c = pk_new_context(&limits);
pk_set_data(c, pk_bundled_data, &bundle);
pk_document *d = pk_open_document(c, bytes, n, NULL, &err);
pk_page *p = pk_load_page(d, 0, &err);
pk_rect r = pk_bound_page(p);                     /* in points, from the top left */
pk_pixmap *m = pk_new_pixmap(c, (int)(r.x1 * 2), (int)(r.y1 * 2), &err);
pk_clear_pixmap(m, 255, 255, 255, 255);
pk_device *v = pk_new_draw_device(c, m);
err = pk_run_page(p, v, pk_scale(2, 2));
```

A context and all made with it belong to one thread at a time. Two contexts share nothing.

## 2. Its parts

| Part | Source |
|---|---|
| The context, its arena and buffers | `pdfkit.c` |
| Objects, cross-references, repair, pages | `pdfkit.parse.c` |
| Encryption | `pdfkit.crypt.c` |
| Filters and predictors | `pdfkit.filter.c`, `pdfkit.dct.c`, `pdfkit.ccitt.c`, `pdfkit.jbig2.c`, `pdfkit.jpx.c`, and the arithmetic decoder the last two share, `pdfkit.mq.c` |
| Colour spaces and functions | `pdfkit.color.c` |
| Paths, strokes and coverage | `pdfkit.path.c`, `pdfkit.raster.c` |
| Fonts | `pdfkit.font.c`, `pdfkit.truetype.c`, `pdfkit.cff.c`, `pdfkit.type1.c`, `pdfkit.cmap.c`, `pdfkit.names.c` |
| Shadings | `pdfkit.shade.c` |
| A page's content, its images, forms, masks and annotations | `pdfkit.interp.c` |
| The two devices | `pdfkit.draw.c`, `pdfkit.list.c` |
| What is compiled in | `pdfkit.data.c`, `pdfkit.glyphs.c` |
| What the tools that make it need | `pdfkit.tools.c` |

It is compiled with `-ffp-contract=off`, so x86-64 and arm64 draw the same pixels.

## 3. Opening a file

Cross-reference tables and streams, object streams and files saved over many times are read
as the standard has them. A file whose table is missing or wrong is scanned for its objects
from the first byte to the last, the later of two with the same number winning. Encryption
is the standard handler's, revisions 2 to 6 (RC4, AES-128 and AES-256), by the user's
password or the owner's; another handler is `PK_E_UNSUPPORTED`.

## 4. Filters

Flate, LZW (both early-change settings), ASCIIHex, ASCII85, RunLength, DCT, CCITT Group 3
and 4, JBIG2 (generic, symbol, text, halftone and refinement regions, arithmetic, Huffman
and MMR coded, with globals) and JPEG 2000 (both wavelets, every progression, palettes and
opacity), with the TIFF and PNG predictors, in chains. One that breaks off gives what it had.

## 5. Drawing

Coverage is worked out exactly by area, 256 levels a pixel. Strokes are widened by the
device, at the size it draws at, so a page through a display list is the page drawn directly.
Colour is worked in RGB: ICC profiles are taken for the device space of as many parts, and
CMYK is turned to RGB by a table of what a common press profile gives, measured from the
pictures MuPDF and PDFium draw, so spot and process
colours are near, not proofed; overprint is not simulated. Transparency is complete: groups,
isolated and knockout, the sixteen blend modes, soft masks by alpha and by luminosity.

A colour or a picture simply laid on an opaque page goes straight onto its pixels. Where something is
blended, a part of a page is first brought to a layer of floating-point colour, and only that
part, which goes back at the end. A letter is drawn once at each size and quarter of a pixel,
kept with the context until its document is dropped, and laid again wherever it comes, on
this page or another: so letters sit to the nearest quarter,
but for those over 96 pixels, which sit exactly.

Annotations are drawn by the appearance they carry; one that has none is not made one.
Form scripts and XFA are not run. Optional content follows the file's default
configuration.

## 6. Fonts

TrueType, Type 1, CFF, OpenType, CID-keyed fonts of each, and Type 3 are drawn from the file;
hints are not followed. A font that is not in the file is stood in for, at the widths the file
gives: the standard 14 and whatever is like them by Liberation Sans, Serif and Mono; Symbol
and ZapfDingbats by Noto Sans Symbols 2 and, for what it has not, Noto Sans CJK; a Chinese,
Japanese or Korean one by Noto Sans CJK, by way of Adobe's CMaps. The pieces that tall
brackets are built of, in Symbol, have no stand-in and are left out.

Liberation, Noto Sans Symbols 2 and the CMaps are compiled in. Noto Sans CJK is 16 MB, so it
is a file, `libs/pdfkit/data/noto_sans_cjk_jp.otf`, whose bytes the caller hands over.
pdfkit asks for each by name, through the function `pk_set_data` is given, only when a page
needs it.

`libs/pdfkit/data/cmaps.bin` and `pdfkit.glyphs.c` are made by `tools/gen/pdfcmaps.c`
and `tools/gen/pdfnames.sh`, each of which says how at its top.

## 7. Bounds

`pk_limits` holds them all, and each ends a page with its own code and nothing kept:

| Bound | Code | Unless said |
|---|---|---|
| Bytes held at once | `PK_E_MEMORY` | 256 MiB |
| Objects and forms inside one another | `PK_E_DEPTH` | 64 |
| Pixels in one pixmap, refused before it is made | `PK_E_SIZE` | 64 million |
| Steps of reading and drawing: an object, an operator, a row | `PK_E_WORK` | 64 million |
| The caller's word (`stop`), asked while there is work | `PK_E_STOPPED` | never |

What a page has that pdfkit cannot read is left out and counted (`pk_page_skipped`); the rest
is drawn. There is no time among them: a page takes the same steps on every machine, so it is drawn on
all of them or on none. The caller's caps are all it trusts: whoever draws other people's files
should do it in a process that can be ended.

## 8. Tests

- `libs/pdfkit/tests/test/`: `pdfkit_parse`, `pdfkit_filters`, `pdfkit_render`, `pdfkit_fonts`
  and `pdfkit_limits`. The pages in `data/` are our own, the fonts in them drawn by hand, and
  each picture beside its page is what it must be to the byte. A page that differs is left in
  `build/pdfkit/`; after looking at it, that file is the new picture.
- `libs/pdfkit/tests/fuzzing/`: the four harnesses ([TESTING.md](./TESTING.md)).
- `make nightly` draws the same pages with MuPDF and PDFium, which `tools/nightly/pdf_refs.sh`
  fetches, checks against pinned hashes and refuses otherwise, and `build/pdf-compare` says of
  each page whether pdfkit **agrees**, **differs** from both, or whether the two do not agree
  with each other (**ambiguous**). It is a report, kept in the store as `pdf-compare.txt`, and
  gates nothing. Neither is linked into anything, and neither's code is in pdfkit.
