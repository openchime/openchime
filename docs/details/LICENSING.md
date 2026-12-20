# Licensing

One licence, for everything this repository's contributors wrote:

| Path | Licence | SPDX |
|---|---|---|
| the whole repository — `libs/` (every submodule but the data below), `tools/`, `docs/`, `tests/`, `data/` | GNU Affero General Public License v3.0 or later | `AGPL-3.0-or-later` |
| `libs/ttskit/data/` | pronunciation data derived from CMUdict, under its notice (`libs/ttskit/data/cmudict_license`) | BSD-2-Clause-style |
| `libs/pdfkit/data/` | Noto Sans CJK JP (`noto_sans_cjk_jp_license`), and Adobe's CMaps packed (`cmaps_license`) | OFL-1.1; BSD-3-Clause |
| `tests/nightly/data/copyright_basics.pdf` | "Copyright Basics", Circular 1 of the U.S. Copyright Office: a work of the United States government | public domain (17 U.S.C. § 105) |
| `external/` | other people's work under their own terms — see below | — |

`LICENSE` is the AGPL text and covers the repository. There are no
per-directory licence files, because there is no boundary for one to mark.

## Why AGPL, and why it reaches the client too

The daemon is a network server, and AGPL's §13 is the point: someone who runs a
modified openchimed as a service for other people has to offer those users the
modified source. That is the licence doing the one job no other OSI-approved
licence does, and it is the reason a competitor cannot take this code, build a
closed hosted product on top of it, and keep the additions.

The clients are covered by the same licence rather than a permissive one. A
permissive wire library (`libs/ocwire/`) would have been the wire contract that anyone could
reimplement against, which has real value — but it also leaves the strategy
half-applied, since the parts a hosted competitor most wants to differentiate on
are as much client as daemon. Uniformity also removes the linking question
entirely: the wire library is linked by both the daemon and the client, and when every
side of that link carries the same terms there is nothing to reason about.

For the clients specifically, §13 rarely fires — a desktop binary is not
interacted with over a network — so in practice the client terms behave like
GPL-3.0: modify and distribute a client, and the source travels with it.

## Third-party code

Other people's work under their own licences, unchanged: committed under
`external/`, or fetched pinned by `tools/build/`. Each component, its
version, its licence and what uses it are [VENDORS.md](./VENDORS.md).

All are compatible with AGPL-3.0-or-later, so none of them
constrains the choice above. All are permissive but two: Mozilla's CA roots are
MPL-2.0, whose copyleft reaches only the file itself, and which names the GNU
licences as ones its files may be combined under; and LAME, the MP3 encoder a
daemon built with the video export links (ARCH-135), is LGPL-2.0-**or-later**,
which the "or later" makes compatible here as it does libsecret's. One is
data under an attribution licence: the EFF large wordlist, which the clients
show safety words from, is CC BY 3.0 US, used unchanged with its attribution
(by the Electronic Frontier Foundation) beside it in `external/eff-wordlist/`.
SCOWL's word lists, which the spell checker's dictionary is built from, are
under their own permissive notice, kept with them in `external/scowl/Copyright`.
Two consequences worth stating:

- Apache-2.0 is compatible with AGPL-3.0 but **not** with GPL-2.0 — while
  mbedTLS is linked, GPL-2.0 is not an available licence for this project.
- The optional Linux keyring path links **libsecret** and **glib**, which are
  LGPL-2.1-**or-later**. The "or later" is what makes them compatible here;
  LGPL-2.1-only would not be. glibc reaches the same result by its own system
  library exception.

The fonts in `external/fonts/` (Noto Sans, which a call's recording names people
in, and Liberation Sans, Serif and Mono and Noto Sans Symbols 2, which a PDF's
page is drawn with when its own fonts are not in it), like Noto Sans CJK JP
above, are under the SIL Open Font License 1.1, which governs the fonts
themselves and puts no terms on the program they are embedded in. Their
licences are beside them. MuPDF and PDFium are neither vendored nor linked: the
release-candidate's PDF comparison fetches them, pinned, to draw reference
pages, and nothing that ships contains them.

## Contributing

Contributions are accepted under the Developer Certificate of Origin 1.1
([DCO.md](./DCO.md)). Sign off each commit:

    git commit -s

There is no CLA, and copyright is not assigned: contributors keep their own. The
consequence is deliberate and worth stating -- the project cannot be relicensed
without the agreement of everyone who has contributed, so nobody has to trust a
promise about future terms.
