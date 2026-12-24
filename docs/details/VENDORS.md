# OpenChime — Third-Party Dependencies

Every package that goes into building or running OpenChime, how it is pinned, and
its license. Kept current whenever a dependency is added, removed, or bumped.

OpenChime deliberately keeps its dependency surface small and permissive. There
are four ways a dependency enters the build; each row below says which:

| Class | How it's managed | Reproducible? |
|-------|------------------|---------------|
| **Vendored (committed)** | Source committed under `external/` (single headers to full release tarballs) | Yes — frozen in git |
| **Fetched at build** | Downloaded + built by a `tools/build/*.sh` (gitignored output) | Version-pinned in the script |
| **System / OS package** | Provided by the host or base image, linked at build | Pinned by the OS, not by us |
| **Container image** | Base of the container image built from a release tarball; not used for dev or test | Per the image tag |

**License posture:** our own code is AGPL-3.0-or-later throughout
([LICENSING.md](./LICENSING.md)); every *third-party* component linked into the
shipping **daemon** and **TUI** is permissive — MIT, Apache-2.0, Public Domain,
or (for the *optional, dynamically linked* libsecret/glib) LGPL-2.1-or-later —
except Mozilla's CA roots, which are data under MPL-2.0, a file-level copyleft,
and LAME, LGPL-2.0-or-later, in a daemon built with the video export. No
third-party GPL/AGPL code is linked into any shipped binary (a host build's libgcc is GPL-3.0 with the GCC Runtime Library
Exception), and every one of these is compatible with the AGPL.

---

## 1. Vendored source — committed under `external/`

Libraries committed directly to the repo, from single headers to whole release
tarballs (libvpx, opus, speexdsp, Mbed TLS, SDL3), so local and
CI builds share byte-identical sources with zero transitive dependencies
(ARCH-75). "Pinning" = the file is frozen in git; bumping means replacing it.

| Package | Version | Purpose | Used by | Source | License |
|---------|---------|---------|---------|--------|---------|
| **termbox2** | v2.5.0 | Terminal cell grid + input | tuikit (→ TUI) | https://github.com/termbox/termbox2 | MIT |
| **utf8proc** | v2.11.3 | Unicode width + grapheme segmentation (correct emoji/CJK width); NFKC normalization of passwords | tuikit (→ TUI); sdltext (→ graphical clients); the daemon ([AUTH.md](./AUTH.md) §2) | https://github.com/JuliaStrings/utf8proc | MIT (bundled Unicode data under the Unicode license) |
| **qrcodegen** | v1.8.0 | QR codes: the device-code sign-in's URL, for a phone's camera ([AUTH.md](./AUTH.md) §8.11); a second step's setup key, for an authenticator app ([AUTH.md](./AUTH.md) §8.6) | tuikit `tk_qr` (→ TUI); the daemon's setup page | https://github.com/nayuki/QR-Code-generator | MIT |
| **Argon2** | 20190702 (the reference implementation) | Password hashing, Argon2id ([AUTH.md](./AUTH.md) §2): `argon2.c`, `core.c`, `encoding.c`, `ref.c`, `thread.c`, `blake2/`, as released, each compiled with its own flags (`tools/make/deps.mk`) | Daemon | https://github.com/P-H-C/phc-winner-argon2 | CC0-1.0 or Apache-2.0 |
| **Common passwords** | SecLists, `xato-net-10-million-passwords-1000000.txt` at commit `c205c36`, as published (`external/pwlist/`) | The passwords of 15 to 128 characters a new one may not be, lowercased: derived by the build (`tools/make/programs.mk`) and compiled in by `tools/build/pw_common.sh` | Daemon | https://github.com/danielmiessler/SecLists | MIT |
| **EFF large wordlist** | as published at https://www.eff.org/dice (`eff_large_wordlist.txt`, 7,776 words, SHA-256 `addd35536511597a02fa0a9ff1e5284677b8883b83e986e43f15a3db996b903e`; `external/eff-wordlist/`) | The safety words of an encrypted DM ([PRIVATE-DM.md](./PRIVATE-DM.md) §5): compiled into the client core by `tools/build/eff_words.sh`, in its published order | Client core (→ every client) | https://www.eff.org/dice | CC BY 3.0 US |
| **SCOWL** | 2020.12.07, its English, American and British lists to size 60, as published (`external/scowl/`, with its `Copyright` and `README`) | The words spellcheck knows and how common each is: derived by `tools/build/spell_words.sh` and compiled in by `tools/build/embed_res.sh` | Clients (`libs/octext/src/oct/spell.c`); not the daemon, which does not link it | http://wordlist.aspell.net/ | SCOWL's own permissive licence (copyright and permission notice, MIT-like), with public-domain sources |
| **jsmn** | commit-pinned (upstream has no release tags) | Minimal JSON tokenizer | Daemon (OIDC/webhook JSON); client app-core (`libs/ocapp/src/oca/summary.c`) | https://github.com/zserge/jsmn | MIT |
| **picohttpparser** | commit-pinned | HTTP/1.1 request line and header parsing for the daemon's one HTTP stack (ARCH-32) | Daemon (`libs/openchimed/src/ocd/http.c`) | https://github.com/h2o/picohttpparser | MIT (or the Perl licence; we use it under MIT) |
| **miniaudio** | 0.11.25 | Audio device I/O — capture and playback over WASAPI, CoreAudio, ALSA/PulseAudio/PipeWire on the desktops (the browser's is `libs/ocav/src/ocv/audio_dev.backend.web.c`, not miniaudio) | Client media library (`libs/ocav/src/ocv/audio_dev.backend.native.c`, the desktop backend under `audio_dev.c`): video messages and the audio client ([AUDIO.md](./AUDIO.md) §3.2) | https://github.com/mackron/miniaudio | Public Domain (Unlicense) **or** MIT-0, at our choice |
| **stb_image_write**, **stb_image**, **stb_truetype** | commit-pinned (stb_truetype v1.28) | JPEG encode of a video message's poster, and PNG encode in the app (stb_image_write); decoding avatars (PNG and JPEG only) and drawing names in a call's recording (stb_image, stb_truetype, [CALLS.md](./CALLS.md) §8); GIF and BMP in the Linux GUI's image decoding (stb_image, behind ARCH-137's caps) | Client media library (`libs/ocav/src/ocv/recorder.c`), `libs/ocgui/src/ocg/composer.c`, `libs/ocgui/src/ocg/platform.linux.c`, and the daemon's `libs/openchimed/src/ocd/callrec_render.c` | https://github.com/nothings/stb | Public Domain **or** MIT, at our choice |
| **Noto Sans** Regular | commit-pinned (unhinted TTF, SHA-256 `f3961a9cde016d41a4879aecda1474d3a36d6bf54fa0e4643de029cc2248b0e8`) | The font a call's recording names people in: Latin, Greek and Cyrillic; compiled into the daemon as data (`build/gen/callrec_font.c`) | `libs/openchimed/src/ocd/callrec_render.c` | https://github.com/notofonts/latin-greek-cyrillic | SIL Open Font License 1.1 (`external/fonts/OFL.txt`) |
| **Liberation** Sans, Serif and Mono, four faces each | 2.1.5 (the release's `liberation-fonts-ttf-2.1.5.tar.gz`) | What stands in for a PDF's standard 14 fonts when they are not in the file; compiled into pdfkit as data ([PDFKIT.md](./PDFKIT.md) §6) | pdfkit | https://github.com/liberationfonts/liberation-fonts | SIL OFL 1.1 |
| **Noto Sans Symbols 2** Regular | unhinted TTF, SHA-256 `c4a0a80f0041ce4be81e2478faad22776d23edb98ae3f0d19bd37044820ecf9d` | The same, for Symbol and ZapfDingbats | pdfkit | https://github.com/notofonts/symbols | SIL OFL 1.1 |
| **Noto Sans CJK JP** Regular | OTF, SHA-256 `68a3fc98800b2a27b371f2fb79991daf3633bd89309d4ffaa6946fd587f375b5` | The same, for a Chinese, Japanese or Korean font; a data file, `libs/pdfkit/data/`, too large to compile in | pdfkit | https://github.com/notofonts/noto-cjk | SIL OFL 1.1 |
| **cmap-resources** (Adobe) | the CMaps ISO 32000-2 names, packed | What the codes of a CJK font mean, when a PDF names a CMap without carrying it: `libs/pdfkit/data/cmaps.bin`, made by `tools/gen/pdfcmaps.c`; compiled in | pdfkit | https://github.com/adobe-type-tools/cmap-resources | BSD-3-Clause |
| **agl-aglfn** and the Core 14 metrics (Adobe) | the Adobe Glyph List, `zapfdingbats.txt`, `Symbol.afm` and `ZapfDingbats.afm` | What a glyph's name is in Unicode, and the two symbol fonts' encodings and widths: `libs/pdfkit/src/pk/pdfkit.glyphs.c`, made by `tools/gen/pdfnames.sh` | pdfkit | https://github.com/adobe-type-tools/agl-aglfn | BSD-3-Clause; the metrics under Adobe's notice in each file |
| **libfvad** | commit `532ab666` (2024-02-07; upstream has no release tags) | Voice-activity detection: where an utterance ends (the WebRTC detector as a C library on its own) | Voice input in the graphical clients, Win32 and web (`libs/ocvoice/src/ocvo/segmenter.c`, ARCH-112); never the daemon | https://github.com/dpirch/libfvad | BSD-3-Clause |
| **Mozilla CA roots** | curl's extract, dated (see `tools/gen/ca_roots.sh`) | The roots every outbound HTTPS client verifies against (ARCH-10): S3, central, unfurls, the client's `.well-known` fetch | Daemon + every client (`build/gen/ca_roots.c`, generated from `external/ca-roots/cacert.pem`) | https://curl.se/docs/caextract.html | MPL-2.0 (the certificate data) |
| **quickjs-ng** | 0.18.0 (the release tarball, SHA-256 `28bcd89aa3683fd2a946537e5ce3f11cc46b5cbf3383c7561aaef3df5ff9f1dd`) | The in-workspace apps' JavaScript engine ([APPS.md](./APPS.md) §10): `quickjs.c`, `libregexp.c`, `libunicode.c`, `dtoa.c` and their headers, as released, compiled with `-D_GNU_SOURCE` (`tools/make/deps.mk`). `quickjs-libc`, its file, process and socket modules, is not vendored | Daemon | https://github.com/quickjs-ng/quickjs | MIT |
| **WAMR** (WebAssembly Micro Runtime) | 2.4.6 (the release tarball, SHA-256 `6a8de3f74671a72698b4bd61a96c1ce8966db077b2adad7b720757cfd9caff62`) | The in-workspace apps' WebAssembly host ([APPS.md](./APPS.md) §10): the runtime's common code, the fast interpreter and its loader, the thread manager (which is what lets a loop that calls nothing be stopped), the memory allocator and the Linux platform layer, as released, compiled with the definitions in `tools/make/deps.mk`. No AOT or JIT compiler, no WASI, no libc of its own and no SIMD, threads, reference types, exceptions or GC. **No assembly, and no code for one CPU:** the daemon's two imports are WAMR's raw natives, called from C, so none of WAMR's per-CPU call trampolines is vendored (its pure-C one stands in, unused), no target is named, and its one inline instruction (`wrgsbase`) is switched off. UndefinedBehaviorSanitizer's alignment and pointer-overflow checks are off for WAMR's files, for what it does by design (`tools/make/deps.mk`). Its security releases are taken promptly | Daemon | https://github.com/bytecodealliance/wasm-micro-runtime | Apache-2.0 WITH LLVM-exception |
| **MicroPython** | 1.29.0 (the release tarball, SHA-256 `d925a7c664e79a2bdf3dfcb285ba5e2237041cc35a0bd4ee573b6c5711efeca0`) | The in-workspace apps' Python interpreter ([APPS.md](./APPS.md) §10): its core (`py/`), the modules `json`, `re`, `binascii` and `hashlib` from `extmod/` with the regular-expression and SHA-256 code they use (`lib/re1.5`, `lib/crypto-algorithms`), and its embedding port's common header (`ports/embed`), as released, none of it changed. Built by `libs/pykit`'s configuration, with a header of pykit's included before each source (`tools/make/deps.mk`), which is what gives each app an interpreter state of its own; the one file that would define the shared one, `py/mpstate.c`, is not compiled. No file system, operating system, socket, thread or machine module, no native code emitter, and no code for one CPU. Its generated headers are built into `build/gen/micropython` by its own makefile and Python scripts, with the release's version and date. An update is a new copy of these files | Daemon | https://github.com/micropython/micropython | MIT (`lib/re1.5` BSD-3-Clause, its text, which the release leaves out, in `external/re15`; `lib/crypto-algorithms` public domain) |
| **SQLite** (amalgamation) | 3.53.4 | The daemon's database (ARCH-2), compiled in with `SQLITE_ENABLE_FTS5`. **Not linked by any client** (ARCH-88) | Daemon + tests (`external/sqlite/sqlite3.c`) | https://sqlite.org | Public Domain |
| **speexdsp** | 1.2.1 | The acoustic echo canceller (`speex_echo_state`), behind the processor seam ([AUDIO.md](./AUDIO.md) §3.3) | Client media library (`libs/ocav/src/ocv/processor.c`) — voice input (ARCH-112) and the audio client; never the daemon | https://www.speex.org | BSD-3-Clause |
| **libopus** | 1.6.1 | Opus encode and decode | Client media library — video messages (ARCH-110) and the audio client (ARCH-73); the daemon, to encode read-aloud (ARCH-111) | https://opus-codec.org | BSD-3-Clause |
| **libvpx** | 1.17.0 | VP9 encode and decode | Client media library — video messages (ARCH-110) and screenshare (ARCH-87); the daemon, to decode a video message for its export (ARCH-135) and to make a call's recording (ARCH-136) | https://chromium.googlesource.com/webm/libvpx | BSD-3-Clause (with a separate patent grant) |
| **libavc** | 1.10.0 | H.264 encode (Constrained Baseline), the encoder and the common code it uses | Daemon: the export of a video message (ARCH-135) | https://github.com/ittiam-systems/libavc | Apache-2.0 |
| **LAME** | 3.100 | MP3 encode (`libmp3lame` alone) | Daemon: the export of a video message (ARCH-135) | https://lame.sourceforge.io | LGPL-2.0-or-later |
| **Mbed TLS** | 3.6.7 | TLS transport (client + daemon), certificate verification, ACME's JWS, CSRs and challenge certificates, SHA-256, ES256 verify; calls' end-to-end encryption — X25519, HKDF, AES-GCM, CTR-DRBG for HPKE and SFrame (ARCH-113) | Daemon + client (`libs/ocnet/src/ocn/tls.c`, `libs/occrypt/`) | https://github.com/Mbed-TLS/mbedtls | Apache-2.0 **OR** GPL-2.0-or-later (dual; we use it under Apache-2.0) |
| **SDL3** | 3.4.14 | Windowing, input, GPU-accelerated 2D renderer for the graphical clients | GUI client (`libs/ocgui/src/ocg/`, oc_gfx), Windows, Linux and web | https://github.com/libsdl-org/SDL | zlib (no notice required in binary distributions) |
| **libjpeg-turbo** | 3.2.1 | JPEG decode and encode, the libjpeg API alone, for image previews (ARCH-137) | Daemon (`libs/openchimed/src/ocd/preview.c`); the Linux GUI's image decoding (`libs/ocgui/src/ocg/platform.linux.c`) | https://github.com/libjpeg-turbo/libjpeg-turbo | IJG, BSD-3-Clause and zlib (`LICENSE.md`) |
| **libspng** | 0.7.4 | PNG decode and encode, for image previews (ARCH-137) | Daemon (`libs/openchimed/src/ocd/preview.c`); the Linux GUI's image decoding (`libs/ocgui/src/ocg/platform.linux.c`) | https://github.com/randy408/libspng | BSD-2-Clause |
| **miniz** | 3.1.2 | The zlib libspng inflates and deflates with (`SPNG_USE_MINIZ`), so no system zlib is linked; and pdfkit's | Daemon and the Linux GUI, inside libspng; the daemon's pdfkit | https://github.com/richgel999/miniz | MIT |
| **libwebp** | 1.6.0 | WebP decode and encode (libwebp and libsharpyuv), for image previews (ARCH-137) | Daemon (`libs/openchimed/src/ocd/preview.c`); the Linux GUI's image decoding (`libs/ocgui/src/ocg/platform.linux.c`) | https://chromium.googlesource.com/webm/libwebp | BSD-3-Clause (with a separate patent grant) |

**speexdsp** is committed in `external/speexdsp/` as Xiph's 1.2.1 release
tarball, unmodified, its `COPYING` with it. `tools/build/speexdsp.sh` builds
it out of tree, static and floating point, `native` for `make test` and
`windows` for the Win32 client, into `build/deps/speexdsp-1.2.1[-win]/`
(gitignored); nothing is downloaded. The daemon links none of it.

**libopus** is committed in `external/opus/` as Xiph's 1.6.1 release
tarball, unmodified, its `COPYING` with it. `tools/build/opus.sh` builds it
out of tree, static, `native` for `make test` (with `OC_ARCH`, another
architecture's) and `windows` for the Win32 client, into
`build/deps/opus-1.6.1[-win]/` (gitignored); nothing is downloaded. The daemon
links it only to encode read-aloud renders (ARCH-111); it relays Opus without
decoding it (ARCH-73). BSD-3-Clause, whose binary-redistribution clause wants
the notice carried with a shipped client.

**libvpx** is committed in `external/libvpx/` as WebM's 1.17.0 release
tarball, unmodified, its `LICENSE` and `PATENTS` with it (the tarball was
verified against the WebM release signing key, fingerprint 8DA7 0C3B 2338 B012
BAB3 0EE5 1C1C 1A9A 2A45 D4D4). `tools/build/libvpx.sh` builds it out of
tree, **static-only**, VP9-only and real-time-only, with no examples, tools,
docs or unit tests, `native` for `make test` (with `OC_ARCH`, another
architecture's, as `make ARCH=aarch64` asks) and `windows` for the Win32 client,
into `build/deps/libvpx-1.17.0[-win]/` (gitignored); nothing is downloaded. It
needs **nasm** for its assembly; its mingw build threads through winpthreads,
which the Win32 link therefore pulls in statically. The daemon links
libvpx for the export and call recording only; it stores a video message as
opaque bytes (ARCH-110). BSD-3-Clause,
whose binary-redistribution clause wants the notice carried with a shipped
client.

**The image-preview codecs** (ARCH-137) are the daemon's first parser of
untrusted media, so only hardened, maintained decoders are used, each committed
as its upstream released it, unmodified, with its licence beside it, and built
out of tree into `build/deps/<name>-<version>[-arch]/` (gitignored); nothing is
downloaded. **libjpeg-turbo** is in `external/libjpeg-turbo/` as the 3.2.1
release tarball (SHA-256
`c27ad72a68da151177929aa969ae773a2da5ac2af9ce946079314fdac8cece7f`, its signature
verified against the libjpeg-turbo Project's signing key, fingerprint 0338 C8D8
D9FD A62C F9C4 21BD 7EC2 DBB6 F4DB F434); `tools/build/libjpeg_turbo.sh` builds
the static libjpeg API alone with CMake, 8-bit, with its SIMD (nasm on x86_64),
and no TurboJPEG API, tools or tests. **libwebp** is in `external/libwebp/` as
the 1.6.0 release tarball (SHA-256
`e4ab7009bf0629fd11982d4c2aa83964cf244cffba7347ecd39019a9e38c4564`, verified
against the WebP release signing key, fingerprint 6B0E 6B70 976D E303 EDF2 F601
F9C3 D6BD B823 2B5D); `tools/build/libwebp.sh` builds libwebp and libsharpyuv
static with CMake, with no tools, extras, mux or demux, and no threads of its own.
**libspng** is in `external/libspng/` as the v0.7.4 tag's source archive
(SHA-256 `47ec02be6c0a6323044600a9221b049f63e1953faf816903e7383d4dc4234487`), and
**miniz** in `external/miniz/` as the 3.1.2 release's amalgamated `miniz.c`
and `miniz.h` (the release zip's SHA-256
`f0446d863f9c19926ad9483c523fdc42e42b8d4a6a431d27e09d49c79a140d9a`);
`tools/build/libspng.sh` compiles the two single files as plain C into one
static `libspng.a`, libspng pointed at miniz's zlib API, so no system zlib is
linked. Every daemon links all three, and so does the Linux GUI, whose images
(`ocg_plat_image_decode`) decode through them behind the same caps; no other
client links any. stb_image is
deliberately **not** used for previews, whatever it already decodes for avatars
in the call recording: it is convenient and historically weak on malformed
input, and these decoders run on whatever anyone uploads.

**libavc** is committed in `external/libavc/` as ittiam-systems' v1.10.0
release (the tag's source archive, commit `ddc061bd`, SHA-256
`929128fd96907fee6206b6a8a1642eaf28a6e1b0416f4b0d0f44b3f54299563e`), unmodified,
its `LICENSE` and `NOTICE` with it. It is upstream's release rather than the copy
Android carries, which trails it. `tools/build/libavc.sh` compiles only the
**encoder** and the common code it uses, as plain C (and, on aarch64, the
encoder's assembly), static, into `build/deps/libavc-1.10.0[-arch]/`
(gitignored); nothing is downloaded. Upstream's CMake project is not used: it
declares C++ for its tests and fuzzers, so configuring it needs a C++ compiler
for a library that has no C++ in it. Each x86 source is compiled with only the
instruction set its name says it uses (`*_ssse3.c` with `-mssse3`, `*_sse42.c`
with `-msse4.2`, the rest with none) rather than upstream's `-mavx2` on every
file, and the common AVX2 sources, which the encoder never calls, are not built;
the daemon chooses the SSE4.2, SSSE3 or generic path at run time. Linked only by
the daemon, for the export of a video message (ARCH-135).
Apache-2.0, whose notice travels with the binary.

**LAME** is committed in `external/lame/` as the 3.100 release tarball,
unmodified, its `COPYING` with it (SHA-256
`ddfe36cab873794038ae2c1210557ad34857a4b6bdc515785d1da9e175b1da1e`).
`tools/build/lame.sh` builds `libmp3lame` alone out of tree, static, with no
decoder (`--disable-decoder`, so mpglib is not built) and no frontend, into
`build/deps/lame-3.100[-arch]/` (gitignored); nothing is downloaded. Its
library sources are LGPL-2.0-**or-later**, the "or later" being what makes it
compatible with the AGPL; `libmp3lame/fft.c` carries no licence header of its
own and ships under LAME's. MP3's patents have expired. Linked only by a daemon
in the daemon, for the export of a video message (ARCH-135).

**Mbed TLS** is committed in `external/mbedtls/` as the 3.6.7 release
tarball (the 3.6 LTS line), unmodified, its `LICENSE` with it (the tarball was
checked against the SHA-256 upstream publishes beside the release,
`a7e8bcbec0e6f761b4af24f25677626b35f762f68eef79c08677a363212d11f6`). Upstream's
make builds in place, so each script builds a copy and the committed tree is
only read: `tools/build/mbedtls.sh` into `build/deps/mbedtls-3.6.7/` (with
`OC_ARCH`, another architecture's), `tools/build/mbedtls_windows.sh` into
`build/deps/mbedtls-3.6.7-win/` (both gitignored), and
`tools/build/mbedtls_wasm.sh` into `build/deps/wasm/mbedtls`, which `make clean` keeps; nothing is
downloaded. Built as **static** libs (`libmbedtls/libmbedx509/libmbedcrypto.a`),
the native copy with **`MBEDTLS_THREADING`** enabled — the client runs a TLS
network thread per connection and the tests drive several TLS clients
concurrently, which races without it (see [docs/details/TLS.md](./TLS.md)). A bump replaces the tree
and the version in the three scripts and `tools/make/deps.mk`, in one pull
request, so the tree and the build never disagree.

**Why the daemon compiles SQLite in rather than linking the host's (ARCH-20; no
client links SQLite at all, ARCH-88).**
The amalgamation is committed at `external/sqlite/` and built by the
daemon's own rule, so `ldd openchimed` reports libc, libm and the loader and
nothing else.

The deciding argument is not the dependency count, it is what the dependency
carried: linking the host's SQLite meant inheriting whatever that distribution
compiled, **including whether FTS5 was in it**. `libs/openchimed/src/ocd/migrate.c` creates
`messages_fts` as a virtual table `USING fts5`, so a host whose SQLite lacks the
module fails at migration time, on a machine the operator controls and we do not.
Pinning the version turns a deployment risk into a build fact, and the build sets
`SQLITE_ENABLE_FTS5` explicitly.

What this costs is real and worth stating plainly: **SQLite CVE response is
ours.** For an operator who installed the `.deb` or `.rpm`, `apt upgrade` does not
fix a SQLite flaw; it takes an OpenChime release.
The same price is paid for mbedTLS and libopus, which are static, and it is why watching upstream releases is a
standing obligation rather than a nicety. The container image and the tarball
have no distribution update path either way.

`SQLITE_THREADSAFE=1` matches the system library's default, so vendoring changed
no concurrency semantics: several threads hold their own connections (the
dbwriter's writer and its three readers, push, the summary worker and the blob
sweep's reference check). The omissions — extension loading,
deprecated APIs, shared cache, double-quoted string literals — are all things the
daemon provably does not use.

**Attribution when shipping binaries.** Building from source never triggered the
vendored licences' notice requirements; distributing packages does. `openchimed`
links **mbedTLS** (Apache-2.0), **Argon2**, **jsmn**, **picohttpparser**,
utf8proc, qrcodegen, SecLists' list, SQLite, WAMR, MicroPython and the CA roots, and libopus built
with read-aloud,
beside the models' data; every channel ships their texts in full — `/usr/share/doc/openchimed/copyright` on Debian,
`/usr/share/licenses/openchimed/copyright` on RHEL, `COPYRIGHT` in the tarball.
`tools/packaging/licenses.sh` reads them out of the trees the build actually used, so
the notice cannot drift from what was linked, and it **fails the build** if a
licence file is missing rather than shipping a binary without one. termbox2 and
lucide are deliberately absent from that file: they are TUI and client
components. utf8proc, qrcodegen and libopus are in it: the daemon normalizes
passwords with utf8proc, draws the second-step setup page's QR code with
qrcodegen, and encodes read-aloud's audio with libopus.

Since **ARCH-83**, `libs/tuikit/src/tk/` is the in-tree toolbox wrapping termbox2 + utf8proc
(terminal layer + width handling), which the TUI builds on. `libs/octui/src/ocui/main.c`
also calls both libraries **directly** — `utf8proc_iterate` for width, and the
raw `tb_*` grid calls — so the toolbox is the shared layer rather than an
exclusive one.

Committed files: `external/{termbox2/termbox2.h, utf8proc/utf8proc.{c,h},
utf8proc/utf8proc_data.c, qrcodegen/qrcodegen.{c,h} (with its LICENSE), jsmn/jsmn.h, miniaudio/miniaudio.h,
stb/stb_image_write.h, stb/stb_image.h, stb/stb_truetype.h, fonts/NotoSans-Regular.ttf}`, libfvad's `include/` and `src/` trees
(its `LICENSE`, `AUTHORS` and `PATENTS` beside them, compiled as released with
its warnings off, `tools/make/deps.mk`), and **each carries
its licence file**:
termbox2's `LICENSE`, utf8proc's `LICENSE.md`, jsmn's `LICENSE` (extracted
verbatim from the notice in `jsmn.h`, which is where upstream keeps it), and the
`LICENSE` of miniaudio and of stb (each extracted from the notice at the foot of
its header). miniaudio's implementation is compiled in exactly one translation
unit, `ocv/audio_dev.backend.native.c`, with only device I/O enabled. jsmn's
implementation is compiled once, from its header (`tools/make/deps.mk`).
`external/` holds the sources as released and nothing else; what the build
makes of them and what it fetches is under `build/deps/`, which `.gitignore`
ignores with the rest of `build/`.

**SDL3** is committed in `external/SDL3/`: the 3.4.14 release tarball (SHA-256
`30d4aa2b3037718142b32dffd4e72f917ebb6cc5227150e7bb9c45efb2153aeb`) unpacked, without its
`test/`, `examples/`, `docs/` and IDE project folders (`Xcode/`, `VisualC/`, `VisualC-GDK/`,
`android-project/`). Every platform's sources stay, so a Linux client builds the same tree.
`tools/build/sdl3_windows.sh` cross-builds a **static-only** `libSDL3.a` from it with
llvm-mingw into `build/deps/sdl3-3.4.14-win/` (gitignored), and `make build` links it;
`tools/build/sdl3_wasm.sh` builds the web client's copy into `build/deps/wasm/sdl3/`, which `make clean` keeps, and
`tools/build/sdl3_linux.sh` builds the Linux GUI's natively, static, into
`build/deps/sdl3-3.4.14/` (gitignored) for the Linux client, with both the X11 and the Wayland
video backends: SDL opens their client libraries itself when it starts, so the binary links
neither, and the build stops, naming the backend, if the headers of either are missing. All three run
SDL's own CMake out of tree, so the committed source is only read -- the same arrangement as
invoking mbedTLS's make: the dependency's build system stays its own business, and this
tree's stays make. Nothing is downloaded; the tree, the makefile and the
scripts name one version. Bumping it is replacing the tree in one pull
request. zlib-licensed: no notice needs to travel with a shipped binary, so
`tools/packaging/licenses.sh` (daemon-only regardless) is untouched.

## 2. Fetched, and data made from upstream releases

**Toolchains** come this way too (`tools/make/deps.mk`): make fetches each on
first use, pinned by version and SHA-256 in its script (Emscripten by its emsdk
tag, whose own table pins the sum of everything it installs), into `build/deps/`,
and puts it first on `PATH` for every recipe and vendor script, so nothing
depends on what a machine or a runner image happens to have installed.
`make build` needs only cc and c++ (C++17), make, cmake, python3, git, curl, xz, bzip2 and nasm beyond them.
The release's Linux daemon is the exception: it compiles with the build
machine's own gcc 12, on Ubuntu 24.04 so that its glibc 2.39 is the binary's floor
([ARCHITECTURE.md](../ARCHITECTURE.md), ARCH-20), and the arm64 daemon with Ubuntu's cross packages,
installed from the distribution, not fetched.
A bump is the version and the sum in one script and a pull request, built and
tested by the next release-candidate (dispatched by hand); `tools/manual/toolchains.sh`, run by hand, says when upstream
has moved.

| Toolchain | Version | Script | Builds | License |
|-----------|---------|--------|--------|---------|
| **gcc 12** (Ubuntu 24.04's `gcc-12` and `g++-12`, with `gcc-12-aarch64-linux-gnu`, `g++-12-aarch64-linux-gnu` and `libc6-dev-arm64-cross` for arm64; not gcc 11, which leaves read-aloud's kernels unvectorised; the same packages for the daemon and the Linux client) | the distribution's 12.4 | none: installed from Ubuntu's packages on the runner (`release-candidate.yml`, `stage`; `test.yml` for the Linux client) | the release's Linux daemon against glibc 2.39 and the arm64 daemon cross-built from x86 (`make dist PART=packages`, `ARCH=x86_64` or `aarch64`); the Linux client's packages (`make dist PART=linux-client`), against the sysroots below | GPL-3.0 with the GCC Runtime Library Exception |
| **Emscripten** (emsdk) | 6.0.13 | `tools/build/emsdk.sh` | the web client (`make build-web`) and the loader compiled into the daemon | MIT / NCSA |
| **esbuild** | 0.28.2 | `tools/build/widget_deps.sh` | the web widget (`tools/build/widget.sh`), a native program from its own npm package | MIT |
| **llvm-mingw** (clang, lld, LLVM binutils, mingw-w64 headers and CRT) | 20261020 | `tools/build/llvm_mingw.sh` | the Windows GUI and TUI and their libraries (`make build`), through the `x86_64-w64-mingw32-*` names | Apache-2.0 with LLVM exception; mingw-w64 under its own permissive terms |
| **makemsix** (Microsoft msix-packaging, with CMake 3.31.6 to build it) | commit `25a65f5` | `tools/build/makemsix.sh` | the Windows client's MSIX, on Linux (`tools/packaging/build_windows.sh`); built from source because no release compiles with a current clang | MIT (makemsix); BSD-3-Clause (CMake) |
| **WinShell** (NSIS plugin) | the NSIS wiki's `WinShell.zip`, SHA-256 pinned | `tools/build/nsis_plugins.sh` | the installer's Start-menu shortcut AppUserModelID (`tools/packaging/windows/openchime.nsi`); `makensis` itself is Ubuntu's `nsis` | zlib |
| **jsign** | 7.6 | `tools/build/jsign.sh` | Authenticode signing of the Windows binaries and installer against Azure Trusted Signing, on Linux (`tools/release/sign_windows.sh`) | Apache-2.0 |

**The web widget's packages** ([WEB-WIDGET.md](./WEB-WIDGET.md) §8) are fetched by
`tools/build/widget_deps.sh` from the npm registry, each pinned by version and
SHA-512 in `tools/build/widget_deps.sha512`, into `build/deps/widget/`
(gitignored). No package manager runs, and none of their scripts. They are
bundled into the daemon, which serves their notices beside the widget
(`/widget/v1/licenses.txt`):

| Package | Version | License |
|---|---|---|
| **React** (`react`, `react-dom`, `scheduler`) | 18.3.1, 18.3.1, 0.23.2 | MIT |
| **Cloudscape** (`@cloudscape-design/components`, `component-toolkit`) | 3.0.1440, 1.0.0-beta.202 | Apache-2.0 |
| **FormatJS** (`intl-messageformat`; `@formatjs/fast-memoize`, `icu-messageformat-parser`, `icu-skeleton-parser`), which Cloudscape uses | 10.7.18; 2.2.7, 2.11.4, 1.8.16 | BSD-3-Clause; MIT |
| **react-transition-group**, which Cloudscape uses | 4.4.5 | BSD-3-Clause |
| `@babel/runtime`, `clsx`, `dom-helpers`, `prop-types`, which they use | 7.29.20, 1.2.1, 5.2.1, 15.8.1 | MIT |
| `tslib`, which they use | 2.9.1 | 0BSD |

**The Linux client's sysroots** are fetched this way too, pinned, into
`build/deps/` (gitignored), by a script each, and never installed on the
machine: no foreign architecture is added to dpkg, nothing goes through apt,
and no Flatpak runtime lands in the machine's or the user's installation. Each
is a directory the compiler is pointed at (`make dist PART=linux-client`,
`tools/make/dist.mk`), which its script marks
whole with a `.pinned` file and lays out again when its pin moves. Both
architectures are built on one x86 machine with no emulation: arm64 is
cross-compiled with the gcc 12 above, and its binaries are read, not run
([ARCHITECTURE.md](../ARCHITECTURE.md), ARCH-20).

| Input | Version | Script, and its pin | What builds against it | License |
|-------|---------|---------------------|------------------------|---------|
| **Freedesktop SDK and runtime** (`org.freedesktop.Sdk`, `org.freedesktop.Platform`) | branch 26.08, one commit per architecture for each | `tools/build/freedesktop_sdk.sh <x86_64\|aarch64>`; the branch and the four commits in `tools/packaging/linux_client/freedesktop_runtime.conf`, which make also reads | the Flatpak's client, against the SDK (`build/deps/freedesktop-sdk-26.08-<arch>/`); `flatpak build-init` reads the SDK and the runtime, and the Flatpak runs on the runtime | each of the SDK's and the runtime's components under its own free licence |
| **Ubuntu 24.04 arm64 packages** (glibc 2.39 and the development packages of what the client links, with their dependencies) | noble's release pocket, each package by version | `tools/build/sysroot_ubuntu_arm64.sh`; each package's version, sha256 and pool path in `tools/build/sysroot_ubuntu_arm64.list` beside it | the arm64 `.deb`'s and `.rpm`'s client (`build/deps/sysroot-ubuntu-24.04-arm64/`), for `make dist PART=linux-client ARCH=aarch64` on x86 | each package's own (Ubuntu's archive) |

The Freedesktop SDK and runtime come from Flathub through `flatpak` itself,
which is the only client Flathub serves its objects to, into a Flatpak
installation of the tree's own, `build/deps/flatpak-freedesktop-26.08/`
(`FLATPAK_USER_DIR`), at exactly the pinned commit: an OSTree commit is named
by the checksum of everything in it, so a commit checked after the fetch is
the files pinned. The sysroot is the SDK's files checked out again from that
installation as hard links, about 950 MB per architecture. A bump is the
branch and the four commits, which `flatpak remote-info flathub
runtime/org.freedesktop.<Sdk|Platform>/<arch>/<branch>` prints. The Ubuntu
packages are downloaded from Ubuntu's ports mirror
(`https://ports.ubuntu.com/ubuntu-ports/`), each checked against its pinned
sha256 and unpacked with `dpkg-deb -x` into a merged-`/usr` tree whose
absolute links are made relative, about 37 MB; the versions are noble's
release pocket, which the archive never removes. A bump is the list, read
again from the release pocket's signed index. CI keeps both by their pins,
one cache each (`test.yml`).

| Package | Version | Purpose | Used by | Source | License |
|---------|---------|---------|---------|--------|---------|
| **Qwen3.5 2B** (Qwen) | commit `15852e8c` | The summary model: its configuration, tokenizer, licence and weights, **fetched by the daemon on first start** at the pinned commit, each checked against a pinned SHA-256, converted by `openchimed --summary-pack` into `summary.bin` (its SHA-256 pinned too) and run by sumkit in plain C. Never shipped; not fetched at build. The pinned files and the commands that recreate it are below | Daemon (summaries, ARCH-116) | https://huggingface.co/Qwen/Qwen3.5-2B | Apache-2.0 |
| **Kitten TTS mini** (KittenML) | 0.8 | The read-aloud voice model: `kitten_tts_mini_v0_8.onnx` and `voices.npz`, converted by `openchimed --voice-pack` and **committed** as `libs/ttskit/data/voice.bin` (its licence `libs/ttskit/data/voice_license`), run by ttskit in plain C and **shipped beside the daemon** as data. Not fetched at build; the pinned files and the commands that recreate it are below | Daemon (read-aloud, ARCH-111) | https://huggingface.co/KittenML/kitten-tts-mini-0.8 | Apache-2.0 |
| **Moonshine Tiny Streaming (English)** (Moonshine AI) | CDN directory `quantized_26_08_21` | The voice-input recognizer: its six published int8 graphs, `tokenizer.bin` and `streaming_config.json`, converted by `openchimed --recognizer-pack` and **committed** as `libs/sttkit/data/recognizer.bin` (its licence `libs/sttkit/data/recognizer_license`), run by sttkit in plain C and **shipped beside the daemon** as data in `stt/`. Not fetched at build; the pinned files and the commands that recreate it are below | Daemon (voice input, ARCH-112) | https://github.com/moonshine-ai/moonshine | MIT (English models; the legacy non-streaming models for other languages are under a non-commercial licence and are not used) |
| **MediaPipe Selfie Segmentation, landscape** (Google) | `float16/latest`, SHA-256 `490e9ea7…` | The camera's background blur: `selfie_segmenter_landscape.tflite`, converted by `tools/manual/seg_pack.c` and **committed** as `libs/segkit/data/segment.bin` (its licence `libs/segkit/data/segment_license`), run by segkit in plain C and **compiled into the clients**. Not fetched at build; the pinned file and the commands that recreate it are below | Clients (background blur, ARCH-145) | https://ai.google.dev/edge/mediapipe/solutions/vision/image_segmenter | Apache-2.0 |
| **Phonetisaurus** (+ OpenFst, MITLM in its wheel) | 0.3.0 | Trains ttskit's guesser. **Build tool for maintainers only**: never linked, never shipped, not needed to build OpenChime | `tools/build/ttskit_data.sh` | https://github.com/AdolfVonKleist/Phonetisaurus | BSD-3-Clause (OpenFst Apache-2.0, MITLM MIT) |
| **CMUdict** | commit `74790861` | Source of ttskit's pronunciation data, which is generated from it and **committed** (`libs/ttskit/data/en-US/`, its notice in `libs/ttskit/data/cmudict_license`) | Daemon (read-aloud) | https://github.com/cmusphinx/cmudict | BSD-style (two clauses) |

**Read-aloud's voice model** (ARCH-111) is **Kitten TTS mini 0.8**, published by
KittenML under Apache-2.0. ttskit runs it in plain C ([TTSKIT.md](./TTSKIT.md) §5b); nothing of it is
fetched or built at build time. It is converted once into ttskit's own format and
**committed**: `libs/ttskit/data/voice.bin` (86,851,136 bytes), with the model's licence beside it
as `libs/ttskit/data/voice_license` (upstream's `LICENSE`, verbatim). The build copies both into
`tts/` beside `openchimed`, and `tools/packaging/licenses.sh` puts the licence, with CMUdict's
notice, in every package that carries read-aloud.

Its source, pinned:

| File | From | Archived in | SHA-256 |
|---|---|---|---|
| `kitten_tts_mini_v0_8.onnx` | https://huggingface.co/KittenML/kitten-tts-mini-0.8, revision `c02725660cea441db4c383af69f1f26f5cd00947` | `voice-src.part*.gz` | `0f5bbae4fc4800c98dbc544a87ecfa79510de2fb8222db30d12e5bfe9177df91` |
| `voices.npz` | the same repository and revision | `voice-src.part*.gz` | `40ad2638952b77b7b2f30127e2608e169fc69dd256b53bd8aaa3409a33193c42` |
| `LICENSE` | https://github.com/KittenML/KittenTTS, commit `be5758500b731b8fc674acc62ea480d3022b7ebe` | `voice-src.part*.gz` | `787aa312b93eee80b636f35652469df29efdb7582239d6a9c088467555a3c7fd` |

**Recreating `voice.bin` byte for byte.** `openchimed --voice-pack` is in every build of the
daemon, with read-aloud or without. From the archive (below, *The archive*), from the
repository folder:

```
make build/openchimed
tools/build/speech_sources.sh fetch build/speech-src
build/openchimed --voice-pack build/speech-src/voice-src/kitten_tts_mini_v0_8.onnx build/speech-src/voice-src/voices.npz build/voice.bin
cmp build/voice.bin libs/ttskit/data/voice.bin
cmp build/speech-src/voice-src/LICENSE libs/ttskit/data/voice_license
```

Or from the upstream URLs:

```
make build/openchimed
mkdir -p build/voice-src && cd build/voice-src
HF=https://huggingface.co/KittenML/kitten-tts-mini-0.8/resolve/c02725660cea441db4c383af69f1f26f5cd00947
GH=https://raw.githubusercontent.com/KittenML/KittenTTS/be5758500b731b8fc674acc62ea480d3022b7ebe
curl -fsSLO "$HF/kitten_tts_mini_v0_8.onnx"
curl -fsSLO "$HF/voices.npz"
curl -fsSLO "$GH/LICENSE"
sha256sum -c <<'SUMS'
0f5bbae4fc4800c98dbc544a87ecfa79510de2fb8222db30d12e5bfe9177df91  kitten_tts_mini_v0_8.onnx
40ad2638952b77b7b2f30127e2608e169fc69dd256b53bd8aaa3409a33193c42  voices.npz
787aa312b93eee80b636f35652469df29efdb7582239d6a9c088467555a3c7fd  LICENSE
SUMS
cd ../..
build/openchimed --voice-pack build/voice-src/kitten_tts_mini_v0_8.onnx build/voice-src/voices.npz build/voice-src/voice.bin
sha256sum build/voice-src/voice.bin
cmp build/voice-src/voice.bin libs/ttskit/data/voice.bin
cmp build/voice-src/LICENSE libs/ttskit/data/voice_license
```

The `voice.bin` it writes is 86,851,136 bytes with SHA-256
`088b5443f919c988852e8aa83e27ed072e575fcdc40bd006b37a164dd7438ed7`, the same on every run and
machine, and both `cmp`s print nothing. The converter (`libs/ttskit/src/tts/voice_pack.c`) reads the `.onnx`
file and the stored zip with no library, refuses a model whose tensors are not the ones it
expects, and records the two inputs' SHA-256s in the file's header. Converting a different
model or revision is a change to OpenChime ([TTSKIT.md](./TTSKIT.md) §8), not a rebuild.

**The reference renderings** the C forward pass is tested against (`tests/test/data/voice/`)
were made once from the files above, before the engine they were made with was withdrawn.
They cannot be made again; the committed files are the reference ([TTSKIT.md](./TTSKIT.md) §9).

**The camera's background blur** (ARCH-145) runs Google's **MediaPipe Selfie Segmentation**,
its landscape model (256×144), published under Apache-2.0. segkit runs it in plain C on nnkit
([CALLS.md](./CALLS.md) §7.9); nothing of MediaPipe's code is used or linked, only the model's
weights. They are converted once into segkit's own format and **committed**:
`libs/segkit/data/segment.bin` (213,258 bytes, SHA-256
`6e62a1b1c5ca3a5bb73191c840dee9f79252a10b88d16de920cc7bd8425dd5b3`), with the model's
licence beside it as `libs/segkit/data/segment_license`. The build compiles it into the
clients (`tools/build/embed_res.sh`); the daemon has none of it.

| File | SHA-256 |
|---|---|
| [`selfie_segmenter_landscape.tflite`](https://storage.googleapis.com/mediapipe-models/image_segmenter/selfie_segmenter_landscape/float16/latest/selfie_segmenter_landscape.tflite) (the model, float16) | `490e9ea734313e0de10fa0cd9e3c6133e36ea4db2b7a49bde9ef019f72796b8e` |
| `segment.bin`, converted | `6e62a1b1c5ca3a5bb73191c840dee9f79252a10b88d16de920cc7bd8425dd5b3` |

The model is also committed as segkit's test data
(`libs/segkit/tests/test/data/selfie_segmenter_landscape.tflite`), so the converter's test
converts it and compares the result with the committed pack. To recreate `segment.bin`:

    make build/manual/seg_pack
    build/manual/seg_pack libs/segkit/tests/test/data/selfie_segmenter_landscape.tflite build/segment.bin
    cmp build/segment.bin libs/segkit/data/segment.bin

The converter (`libs/segkit/src/sg/segkit.pack.c`) reads the `.tflite` file (FlatBuffers) with
no library, and refuses a model whose operators, options or tensor shapes are not the ones
segkit runs. A different model or revision is a change to OpenChime, not a rebuild.

**Its test pictures and references** (`libs/segkit/tests/test/data/`, with
`tests/test/data/camera_blur.rgb` and `.hand` a copy of one) are five photographs from
**Open Images V7**'s validation set, each **CC BY 2.0** by its Flickr author, named with its
source in `libs/segkit/tests/test/data/manifest`, with the person mask Open Images'
annotators drew for it (**CC BY 4.0**, Google LLC); each is cropped to 16:9 and resized to
256×144. Beside each is the mask **Google's own runtime** computes for it: MediaPipe 1.5.0's
image segmenter, through its C library (`tools/manual/seg_refs.c`), run in a throwaway
`ubuntu:24.04` container. `tools/manual/seg_refs.sh OUT_DIR` makes all three files a
picture again, from the pinned photographs, masks, model and MediaPipe package (its SHA-256
in the manifest), and its output matches the committed files byte for byte. It is run by
hand; no test or build runs it, and none of it ships.

**Voice input's recognizer** (ARCH-112) is **Moonshine Tiny Streaming (English)**, published
by Moonshine AI under MIT. sttkit runs it in plain C ([STTKIT.md](./STTKIT.md) §3–§4); nothing of it is
fetched or built at build time. It is converted once into sttkit's own format and
**committed**: `libs/sttkit/data/recognizer.bin` (40,438,710 bytes), with the model's licence beside
it as `libs/sttkit/data/recognizer_license` (upstream's `LICENSE`, verbatim). The build copies both
into `stt/` beside `openchimed`, and `tools/packaging/licenses.sh` puts the licence in every package
that carries voice input.

Its source, pinned — the files as published in a dated CDN directory that is never
overwritten, already quantized to int8, and the licence at a pinned commit:

| File | From | Archived in | SHA-256 |
|---|---|---|---|
| `frontend.model.ort` | https://download.moonshine.ai/model/tiny-streaming-en/quantized_26_08_21/ | `recognizer-src.part*.gz` | `5121b561417b638afce0c6c31b760e37c93cf97f80d9b0031aad1fe7b6f25d61` |
| `frontend.weights.ort` | the same directory | `recognizer-src.part*.gz` | `217da24ac6f522ebf02da8ef288e77d1ac68d50d4a6821433182e4fbf4204bbd` |
| `encoder.ort` | the same directory | `recognizer-src.part*.gz` | `a8414e1a5dedf9f2093d7680601dd8a9b0433e7020260eafe0e370ead91134ca` |
| `adapter.ort` | the same directory | `recognizer-src.part*.gz` | `22ecc949e146c49667fda28d102d4e30749a107dc88a396292aa8f277ef1347c` |
| `cross_kv.ort` | the same directory | `recognizer-src.part*.gz` | `143a36667b8d05fd9d04e8c337b7ee121f37ef299aea6b3d82bdb3d3401950b4` |
| `decoder_kv.ort` | the same directory | `recognizer-src.part*.gz` | `8852553f312adb6c9aa4d17418015049b30f412209ee569d336548c0044627de` |
| `tokenizer.bin` | the same directory | `recognizer-src.part*.gz` | `6884b35fd6377d4c4d32336a0bc152f36b64d1e45b6503683cdc238250a8472d` |
| `streaming_config.json` | the same directory | `recognizer-src.part*.gz` | `74fe5ddebd63b17caf59e8a3b18c17547ff7bce1642050edbb1c3962674f8950` |
| `LICENSE` | https://github.com/moonshine-ai/moonshine, commit `234f60faa0eb388b01cdf7e60aca232af37aefda` | `recognizer-src.part*.gz` | `fa7d1174dd8af6a7cd280be20b80d10095ed4c19b5b20b61a7715c3ad790dc5f` |

**Recreating `recognizer.bin` byte for byte.** `openchimed --recognizer-pack` is in every build
of the daemon, with voice input or without. From the archive (below), from the repository
folder:

```
make build/openchimed
tools/build/speech_sources.sh fetch build/speech-src
build/openchimed --recognizer-pack build/speech-src/recognizer-src build/recognizer.bin
cmp build/recognizer.bin libs/sttkit/data/recognizer.bin
cmp build/speech-src/recognizer-src/LICENSE libs/sttkit/data/recognizer_license
```

Or from the upstream URLs:

```
make build/openchimed
mkdir -p build/recognizer-src && cd build/recognizer-src
CDN=https://download.moonshine.ai/model/tiny-streaming-en/quantized_26_08_21
GH=https://raw.githubusercontent.com/moonshine-ai/moonshine/234f60faa0eb388b01cdf7e60aca232af37aefda
for f in frontend.model.ort frontend.weights.ort encoder.ort adapter.ort cross_kv.ort decoder_kv.ort \
         tokenizer.bin streaming_config.json; do curl -fsSLO "$CDN/$f"; done
curl -fsSLO "$GH/LICENSE"
sha256sum -c <<'SUMS'
5121b561417b638afce0c6c31b760e37c93cf97f80d9b0031aad1fe7b6f25d61  frontend.model.ort
217da24ac6f522ebf02da8ef288e77d1ac68d50d4a6821433182e4fbf4204bbd  frontend.weights.ort
a8414e1a5dedf9f2093d7680601dd8a9b0433e7020260eafe0e370ead91134ca  encoder.ort
22ecc949e146c49667fda28d102d4e30749a107dc88a396292aa8f277ef1347c  adapter.ort
143a36667b8d05fd9d04e8c337b7ee121f37ef299aea6b3d82bdb3d3401950b4  cross_kv.ort
8852553f312adb6c9aa4d17418015049b30f412209ee569d336548c0044627de  decoder_kv.ort
6884b35fd6377d4c4d32336a0bc152f36b64d1e45b6503683cdc238250a8472d  tokenizer.bin
74fe5ddebd63b17caf59e8a3b18c17547ff7bce1642050edbb1c3962674f8950  streaming_config.json
fa7d1174dd8af6a7cd280be20b80d10095ed4c19b5b20b61a7715c3ad790dc5f  LICENSE
SUMS
cd ../..
build/openchimed --recognizer-pack build/recognizer-src build/recognizer-src/recognizer.bin
sha256sum build/recognizer-src/recognizer.bin
cmp build/recognizer-src/recognizer.bin libs/sttkit/data/recognizer.bin
cmp build/recognizer-src/LICENSE libs/sttkit/data/recognizer_license
```

The `recognizer.bin` it writes is 40,438,710 bytes with SHA-256
`4ec535eb9ce144f3328879c5e54ad863519dbfe7440acd178168ed6332e6d21b`, the same on every run and
machine, and both `cmp`s print nothing. The converter (`libs/sttkit/src/stt/recognizer_pack.c`) reads the
`.ort` files (FlatBuffers) with no library, refuses a model whose tensors or operators are not
the ones it expects, and records the eight inputs' SHA-256s in the file's header;
`openchimed --recognizer-pack --list DIR` prints every graph it reads. Converting a different
model or revision is a change to OpenChime ([STTKIT.md](./STTKIT.md) §7), not a rebuild.

**The references** the C forward pass is tested against (`libs/sttkit/tests/test/data/recognizer/`) were made
once from the files above, before the engine they were made with was withdrawn. They cannot be
made again; the committed files are the reference ([STTKIT.md](./STTKIT.md) §8).

**The archive.** Every file above is kept as an attachment of the project's public tracker, so
the speech data can be remade when an upstream URL is gone. The two source bundles are split under the attachment size limit.

| Attachment | Holds | SHA-256 |
|---|---|---|
| [`voice-src.part0.gz`](https://github.com/user-attachments/files/35148170/voice-src.part0.gz), [`.part1.gz`](https://github.com/user-attachments/files/35148174/voice-src.part1.gz), [`.part2.gz`](https://github.com/user-attachments/files/35148175/voice-src.part2.gz) | `voice-src.tar.gz`, joined: the voice model's three files above | the joined bundle `27758cb22f0969cf5440a5f48dd4e158b98963c62446707b49562f08dd0cf5e1` |
| [`recognizer-src.part0.gz`](https://github.com/user-attachments/files/35148176/recognizer-src.part0.gz), [`.part1.gz`](https://github.com/user-attachments/files/35148172/recognizer-src.part1.gz) | `recognizer-src.tar.gz`, joined: the recognizer's nine files above | the joined bundle `33c6a2062d7f01009942eaf2021d83318ff26258bdb0ebe08a1de8a4079c31c9` |
| [`SHA256SUMS-archive.txt`](https://github.com/user-attachments/files/35148169/SHA256SUMS-archive.txt), [`SHA256SUMS-inputs.txt`](https://github.com/user-attachments/files/35148171/SHA256SUMS-inputs.txt) | the SHA-256 of every attachment and bundle, and of every file inside the two bundles (the ones the tables above record) | `b06b80e8…`, `f748d001…` |

`tools/build/speech_sources.sh fetch DIR` downloads the seven, joins the bundles, checks each
against `tools/build/speech_sources.sha256`, unpacks `DIR/voice-src` and `DIR/recognizer-src`,
and checks every source file against `SHA256SUMS-inputs.txt`;
a file that does not match stops it, named. `tools/build/speech_sources.sh check DIR` repeats the
checks on a copy, with no network. It is a maintainer's tool: nothing in the build, the suites or
CI fetches from the archive.

**The summary model** (ARCH-116) is Qwen3.5 2B, from Qwen's repository at commit
`15852e8c16360a2fea060d615a32b45270f8a8fc`, run by sumkit ([SUMKIT.md](./SUMKIT.md)). Nothing of it is in the
tree or the packages: the daemon fetches it on first start, checks it and converts it
([SUMMARIES.md](./SUMMARIES.md) §6). The pinned files (`libs/openchimed/src/ocd/sum_fetch.h`):

| File | SHA-256 |
|---|---|
| `config.json` | `ed1c1723241f23f7f4e23430759cbd7dcfb4103cbdfe052bfe7626b57c2615b4` |
| `tokenizer.json` | `5f9e4d4901a92b997e463c1f46055088b6cca5ca61a6522d1b9f64c4bb81cb42` |
| `LICENSE` | `bbedc3fda3305820b977265f01b8619d87570a6739de3a5582c3464840f1e57a` |
| `model.safetensors-00001-of-00001.safetensors` (4,548,221,488 bytes) | `aa33250c4fc64891ddfaba3a314fd9542ea371843c387178b425fbcc5ed680b1` |
| `summary.bin`, converted (1,399,305,116 bytes) | `c982e72f2e47f7d4e71cc5e977444c4641dcbefe2bb8ebeef6815374c19bf044` |

To recreate `summary.bin` by hand, with `R` the commit:

    for f in config.json tokenizer.json LICENSE; do
      curl -fsSLo "SRC/$f" "https://huggingface.co/Qwen/Qwen3.5-2B/resolve/$R/$f"; done
    curl -fsSLo SRC/model.safetensors \
      "https://huggingface.co/Qwen/Qwen3.5-2B/resolve/$R/model.safetensors-00001-of-00001.safetensors"
    sha256sum SRC/*                                   # against the table
    openchimed --summary-pack SRC summary.bin && sha256sum summary.bin

`openchimed --summary-pack --full SRC full.bin` writes the same model unquantised, for
`sum_check` ([SUMKIT.md](./SUMKIT.md) §6). The references in `libs/sumkit/tests/test/data/summary/` were made once from the
same unquantised weights, before the engine they were made with was withdrawn; they cannot be
made again. Unsloth's `Q4_K_M` conversion, the file the previous engine ran, is the
quantisation's baseline ([SUMKIT.md](./SUMKIT.md) §4) and nothing more.

**The web client** (`make build/web/openchime.js`) builds its own copies with Emscripten into
`build/wasm/` (gitignored): `tools/build/mbedtls_wasm.sh` from the committed
mbedTLS (`external/mbedtls/`), `tools/build/sdl3_wasm.sh` from the committed
SDL3 (`external/SDL3/`), and `tools/build/media_wasm.sh` for libvpx, libopus and speexdsp from
`external/libvpx/`, `external/opus/` and `external/speexdsp/`.

## 3. System / OS packages (linked at build)

Provided by the host toolchain (local dev / CI) or the Debian base of the
container image; their versions track the OS, not this repo.

| Package | Purpose | Used by | Link | Source | License |
|---------|---------|---------|------|--------|---------|
| **glibc `resolv`** (`libresolv`) | DNS **SRV** lookup for workspace resolution (REQ-010) | TUI only (Linux) | `-lresolv` | glibc | LGPL-2.1 (glibc) |
| **pthreads** | Threads (net thread, queues, dbwriter) | Daemon + client | `-lpthread` | glibc | LGPL-2.1 |
| **libsecret** | OS keyring (Secret Service) backend for the session token on Linux (`libs/ocplat/src/ocp/secret.linux.c`); Windows uses Credential Manager via `advapi32`, no vendored dependency | Linux TUI (optional) and Linux GUI (required) credential store | `pkg-config libsecret-1`, gated by `-DOC_HAVE_LIBSECRET` | https://gitlab.gnome.org/GNOME/libsecret | LGPL-2.1 |
| **GLib / GIO** | D-Bus, spoken directly through GDBus: desktop notifications (`libs/ocplat/src/ocp/osnotify.linux.c`), the AT-SPI accessibility provider (`libs/ocgui/src/ocg/a11y.linux.c`), and the desktop portals for capture and settings (`libs/ocav/src/ocv/capture.linux.c`, `libs/ocgui/src/ocg/platform.linux.c`); for the TUI, only what libsecret pulls in | Linux GUI; TUI (only when libsecret present) | `pkg-config gio-2.0` (GUI); via libsecret (TUI) | https://gitlab.gnome.org/GNOME/glib | LGPL-2.1-or-later |
| **FreeType** | Glyph rasterization: sdltext's Linux backend (`libs/sdltext/src/st/sdltext.linux.c`, ARCH-106) | Linux GUI, the `sdltext_layout` suite | `pkg-config freetype2` | https://freetype.org | FreeType License (BSD-style, with credit) or GPL-2.0, at our choice; we use the FTL |
| **HarfBuzz** | Text shaping, each run of sdltext's Linux layout | Linux GUI, the `sdltext_layout` suite | `pkg-config harfbuzz` | https://github.com/harfbuzz/harfbuzz | MIT ("Old MIT") |
| **fontconfig** | System font families (ARCH-97, `system-ui`) and the fallback face for a character the family lacks | Linux GUI, the `sdltext_layout` suite | `pkg-config fontconfig` | https://www.freedesktop.org/wiki/Software/fontconfig/ | MIT-style (HPND) |
| **libpipewire** | Reading the camera's and the screen's frames from the PipeWire stream the Camera and ScreenCast portals open (`libs/ocav/src/ocv/capture.linux.c`) | Linux GUI | `pkg-config libpipewire-0.3` | https://pipewire.org | MIT |

`libsecret`/`glib` are **dynamically linked**, and optional for the TUI: the Linux TUI's build detects
libsecret via `pkg-config` and compiles the keyring backend, else compiles a stub
and that machine then persists no credential at all (headless / no D-Bus).

**The Linux GUI's packages** — FreeType, HarfBuzz, fontconfig, GIO, libsecret
and libpipewire — are **required and dynamically linked**, the system's own
copies, as every Linux desktop has them. They are found with `pkg-config`,
by the Linux sources that use them, and the build stops before it compiles
them, naming the `pkg-config` names it cannot find; the daemon
(`make build-daemon`) never needs them. None of them is linked into the
daemon or the test binary. The client's `.deb` and `.rpm` depend on the
distribution's packages of all six, Ubuntu 24.04's for the build (arm64's
from the pinned sysroot, §2); the Flatpak links the same libraries from the
Freedesktop runtime (§2), libsecret included, so it adds no module of its
own: in the sandbox libsecret reaches the desktop's Secret Service over the
session bus, as the packages' does. SDL3's own X11 and Wayland client libraries are
not linked at all: SDL opens them when it starts (§1, "SDL3"), so only their
development headers are needed, to build it.

- **Local build headers:** `libsecret-1-dev` for the keyring backend. SQLite needs
  none — it is compiled from the committed amalgamation.
- **CI installs:** `bzip2`, `nasm` and `xz-utils` (and `gdb`, and `ffmpeg` for
  `ffprobe`, neither linked); every compiler but the runner's own gcc is
  fetched by make (the toolchains above). For the Linux GUI's build and
  tests, `test.yml` installs the development packages of the
  group above, the X11, Wayland, xkbcommon, EGL, OpenGL and libdecor headers
  SDL3's Linux build needs, `fonts-dejavu-core`, `dbus`, `pipewire` and
  `wireplumber` ([DEVELOPMENT.md](./DEVELOPMENT.md), "The Linux GUI"). The Windows TUI and GUI (`make build`) need
  neither libsecret nor libresolv: the mingw build reaches DNS through
  `DnsQuery` and the credential store through Credential Manager.

## 4. Container images — deployment only

| Image / tool | Version | Purpose | License | Source |
|--------------|---------|---------|---------|--------|
| **Debian** | `trixie-slim` | Runtime base of the container image (glibc 2.41, above the binary's 2.39 floor) | mixed (base OS) | https://www.debian.org |
| **Litestream** | 0.5.17 | In the image only: streams `openchime.db` and the identity to the deployment's bucket, each to `<prefix>/db` under its own prefix, and restores each onto a box that has none, when the deployment writes its `replica-*` files (ARCH-3, ARCH-39; [CONFIG.md](./CONFIG.md)); a separate program, not linked into the daemon | Apache-2.0 (its `LICENSE` ships in the image at `/usr/share/doc/litestream/LICENSE`) | https://github.com/benbjohnson/litestream |

One image, and it is an **output** rather than a tool: the OCI image the staging
build builds and the release tags (ARCH-20/76), and anyone can build from a release tarball. Nothing is compiled in it: the Dockerfile
lays the release tarball's daemon, speech data and web client onto the base
(`tools/packaging/image_context.sh`), so the image carries the same binary as the
packages, and the arm64 image is built on the x86 runner with no emulation. It
adds no packages: the daemon links everything it needs, CA roots included.

Litestream is the one other program in it. `tools/packaging/image_context.sh` fetches
the release's static `litestream-0.5.17-linux-{x86_64,arm64}.tar.gz` for the
image's architecture and checks it against the SHA-256 the release publishes
(`checksums.txt`) before unpacking it; the two digests are pinned in the
script, and a version bump changes the version and both digests together. The base has no CA
bundle, so the context also carries the daemon's own Mozilla roots
(`external/ca-roots/cacert.pem`), which Litestream alone is
pointed at. The image carries no Litestream configuration: the entrypoint
writes it at boot from the deployment's `replica-*` files and passes the key in
Litestream's own `LITESTREAM_ACCESS_KEY_ID`/`LITESTREAM_SECRET_ACCESS_KEY`.
Litestream is not in the packages or the tarball: only the image can be told
to replicate.

The image check (`make dist PART=image`, in `release-candidate.yml`) fetches one more tool, never shipped:
**rclone** v1.75.2 (MIT, https://github.com/rclone/rclone), checked against its
published SHA-256, whose `serve s3` is the bucket the image replicates to and
restores from on the runner ([TESTING.md](./TESTING.md) §3.2). The workflows' other rclone steps
use the runner's Ubuntu `rclone` package, installed through `tools/build/apt.sh`.

The project runs no containers for development or testing (ARCH-36), so this
table holds exactly one image. The sole image the repo builds on is the
`FROM debian:trixie-slim` in `Dockerfile` (the only other images named are
`ubuntu:24.04` and `rockylinux:10`, which the release's apt and dnf smoke checks run under podman) — a tag rather than a digest, which
is the upstream's own stability contract for a base OS.

## 5. Build & dev tooling (not linked into the product)

- **C99 toolchain** — gcc or clang (+ `ar`); the whole tree builds with
  `-std=c99 -Wall -Wextra`.
- **make** — the only build system (no CMake/autotools for OpenChime itself).
- **bash, curl, tar, bzip2, xz, unzip, git, cmake** — used by the
  `tools/build/*.sh` fetch scripts; cmake by SDL3's own builds too.
- **python3** — by SDL3's own builds, by Emscripten, which is written in it,
  and by the scripts that make MicroPython's generated headers. Nothing of
  OpenChime's own is.
- **pkg-config** — detects libsecret for the TUI, and finds the Linux GUI's
  packages (§3).
- **Emscripten, llvm-mingw** — fetched by make, pinned (§2, "Toolchains").
  `make build` uses the system cc;
  the release uses Ubuntu 24.04's `gcc-12`, and for arm64 Ubuntu's
  `gcc-12-aarch64-linux-gnu`, `g++-12-aarch64-linux-gnu` and `libc6-dev-arm64-cross`.
- **age** (BSD-3-Clause, https://github.com/FiloSottile/age) — Ubuntu's
  package, never fetched or shipped. The nightly suite seals what it finds
  with it (`tools/nightly/seal.sh`), and the private repository opens it
  (`tools/nightly/unseal.sh`).
- **clang with libFuzzer and the sanitizer runtimes** (`libclang-rt-18-dev`)
  — **the nightly suite only**: the fuzzing harnesses and the ThreadSanitizer
  test binary ([TESTING.md](./TESTING.md) §2.2b).
- **Chrome or Chromium** — **the nightly suite only**, the machine's own, never
  fetched or shipped: it runs the web client
  ([TESTING.md](./TESTING.md) §2.2c).
- **"Copyright Basics"**, the U.S. Copyright Office's Circular 1 as published
  (https://www.copyright.gov/circs/circ01.pdf, SHA-256 `a37450360b4b…`,
  `tests/nightly/data/copyright_basics.pdf`) — a real document for the nightly
  suite to open; public domain, never shipped.
- **buildah / podman / skopeo** — **release-candidate and release only**.
  Build, start and push the OCI image, check its digest and copy it to
  `:N-rcK` and `:rc` (the release-candidate),
  copy it to its released tags and move the `:latest` and `:rc` tags (the
  release), daemonlessly.
- **Docker and Docker Compose are NOT used**, anywhere, by anything — not to
  build, not to test, not locally, not in CI. This is a standing constraint;
  see ARCH-36 and the header of `.github/workflows/release-candidate.yml`.

## 6. Windows cross-compile artifacts

The Windows GUI is the portable application (`libs/ocgui/src/ocg/`, ARCH-80) over
`libs/ocgui/src/ocg/`. Its cross-compile, and the Windows TUI's (ARCH-81), use:

| Item | Version | Note | License |
|------|---------|------|---------|
| `tools/build/llvm_mingw.sh`, `build/deps/llvm-mingw-20261020` | 20261020 | The toolchain itself (clang, lld, LLVM binutils, mingw-w64 headers and CRT, UCRT), fetched by make | Apache-2.0 with LLVM exception |
| `tools/build/mbedtls_windows.sh`, `build/deps/mbedtls-3.6.7-win` | 3.6.7 | Windows cross-compile; used by `make build` | Apache-2.0 |
| `tools/build/sdl3_windows.sh`, `build/deps/sdl3-3.4.14-win` | 3.4.14 | Windows cross-compile (static, CMake invoked by the script); used by `make build` | zlib |
| `tools/build/libvpx.sh windows`, `build/deps/libvpx-1.17.0-win` | 1.17.0 | Windows cross-compile (static, nasm); used by `make build` | BSD-3-Clause |
| `tools/build/opus.sh windows`, `build/deps/opus-1.6.1-win` | 1.6.1 | Windows cross-compile (static); used by `make build` | BSD-3-Clause |
| `tools/build/speexdsp.sh windows`, `build/deps/speexdsp-1.2.1-win` | 1.2.1 | Windows cross-compile (static); used by `make build` | BSD-3-Clause |
| Media Foundation (`mfplat`, `mfreadwrite`, `mf`, `mfuuid`) | OS | Camera capture for video messages (`libs/ocav/src/ocv/capture.win32.c`) | Windows system libraries |

## 7. Why libvpx

libvpx is the video codec for video messages and screenshare; why, and
the alternatives rejected, are [CALLS.md](./CALLS.md) §6.4 (ARCH-87).

---

## Lucide (icons, ISC)

Most of the graphical clients' icons come from [Lucide](https://lucide.dev)
(ISC License). We vendor **only the handful of SVGs we use**
(`external/lucide/icons/*.svg` — 41 of them) plus the license
(`external/lucide/LICENSE`).

**Four icons are ours, not Lucide's**, and live outside `external/` for exactly
that reason: `send`, `smile`, `at-sign` and `download`, hand-authored in Lucide's
conventions (24×24, 2px round-capped strokes) under `libs/ocplat/data/icons/`.
Keeping them out of the vendored tree is what keeps the ISC attribution truthful —
it covers Lucide's work and nothing else.
A dev-time program (`tools/gen/icons.c`, run by hand) flattens those SVGs
into platform-agnostic cubic-bezier path data baked into `libs/ocplat/src/ocp/icons.{h,c}`
— so there is **no icon-font dependency** and each native client strokes the same
geometry with its own 2D API (the GUI tessellates the strokes itself for the SDL renderer,
`libs/ocgui/src/ocg/gfx.icons.c`). The
generated `icons.c` carries the ISC attribution in its header. Only the baked
paths ship; nothing is fetched at runtime.

---

## License summary

| License | Packages | Notes |
|---------|----------|-------|
| **MIT** | termbox2, utf8proc, qrcodegen, jsmn, picohttpparser, SecLists' common passwords | Vendored, committed |
| **MIT** | quickjs-ng | Vendored, committed; compiled in, **daemon only** |
| **MIT** | MicroPython | Vendored, committed; compiled in, **daemon only**. Its regular-expression code is BSD-3-Clause, its SHA-256 code public domain |
| **Apache-2.0 WITH LLVM-exception** | WAMR | Vendored, committed; compiled in, **daemon only** |
| **CC0-1.0 or Apache-2.0** | Argon2 (reference) | Vendored, committed |
| **MIT, Apache-2.0, BSD-3-Clause and 0BSD** | The web widget's packages: React, Cloudscape and what they use | Fetched pinned and bundled; compiled into the daemon as data, for a website to load (ARCH-144). Their notices are served beside it and travel with the daemon |
| **MIT** | Moonshine Tiny Streaming (the recognizer) | Converted and committed (`libs/sttkit/data/`), shipped as data, **daemon only** (ARCH-112) |
| **Apache-2.0** | Qwen3.5 2B (the summary model) | Fetched from Qwen and converted by the daemon on first start, never shipped; its licence kept beside it (ARCH-116) |
| **MIT-0 / Public Domain** | miniaudio | Vendored, committed; client only |
| **MIT / Public Domain** | stb_image_write, stb_image, stb_truetype | Vendored, committed; stb_image_write in the client, stb_image in the Linux GUI (GIF and BMP), stb_image and stb_truetype in the daemon's call recordings |
| **CC BY 3.0 US** | The EFF large wordlist | Committed as published (`external/eff-wordlist/`, its licence and attribution beside it); compiled into the client core as data, for the safety words. Its attribution is in the generated table's header and here |
| **SIL OFL 1.1** | Noto Sans Regular | Vendored, committed; compiled into the daemon as data, for a call recording's names |
| **SIL OFL 1.1** | Liberation 2.1.5, Noto Sans Symbols 2, Noto Sans CJK JP | Vendored, committed (`external/fonts/`, `libs/pdfkit/data/`), each with its licence; the daemon's, for PDFs: all but Noto Sans CJK compiled in, that one shipped as data in `pdf/` (ARCH-137) |
| **BSD-3-Clause** | Adobe's CMaps and glyph list | Converted and committed (`libs/pdfkit/data/cmaps.bin` with `cmaps_license` beside it; `pdfkit.glyphs.c`); compiled into the daemon, for PDFs |
| **AGPL-3.0** and **BSD-3-Clause / Apache-2.0** | MuPDF; PDFium | Neither vendored nor linked: the nightly suite fetches both, checks them against the hashes in `tools/nightly/pdf_refs.sh` and runs them to compare pictures with |
| **ISC** | Lucide (icon path data) | Baked into libs/ocplat/src/ocp/icons.c; 41 SVGs + LICENSE vendored. The other 4 icons in that file are our own work (`libs/ocplat/data/icons/`), not ISC-licensed material |
| **Apache-2.0** | Mbed TLS (chosen from its dual license) | Static-linked |
| **BSD-3-Clause** | libvpx (VP9), libopus | Committed and static-linked: both into the graphical clients, Win32 and web (ARCH-110); libopus into the daemon to encode read-aloud renders (ARCH-111); both into the daemon for the export and call recording (ARCH-135, ARCH-136). Permissive, within this repo's posture (mbedTLS is already Apache-2.0, not MIT) |
| **BSD-3-Clause** | speexdsp, libfvad | Voice input in the graphical clients, Win32 and web (ARCH-112): speexdsp committed and static-linked, libfvad vendored and compiled in; **client only** |
| **BSD-2-style** | CMUdict (ttskit's pronunciation data) | Generated data, committed with its notice; daemon only |
| **Apache-2.0** | Kitten TTS mini (data) | Converted and committed (`libs/ttskit/data/voice.bin`, its licence `libs/ttskit/data/voice_license`), shipped beside the daemon |
| **Apache-2.0** | MediaPipe Selfie Segmentation (data) | Converted and committed (`libs/segkit/data/segment.bin`, its licence `libs/segkit/data/segment_license`), compiled into the clients; **client only** (ARCH-145) |
| **CC BY 2.0** and **CC BY 4.0** | Open Images photographs and their person masks | Committed, segkit's test data, each author named in its manifest; never shipped |
| **zlib** | SDL3 | Vendored, committed; static-linked; graphical clients only (Windows, Linux and web) |
| **IJG, BSD-3-Clause and zlib** | libjpeg-turbo | Committed and static-linked: the daemon's image previews (ARCH-137) and the Linux GUI's image decoding. Its notices travel with the daemon |
| **BSD-2-Clause** | libspng | Committed and static-linked: the daemon's image previews (ARCH-137) and the Linux GUI's image decoding |
| **MIT** | miniz | Committed, compiled into libspng: the daemon and the Linux GUI |
| **BSD-3-Clause** | libwebp (and libsharpyuv) | Committed and static-linked: the daemon's image previews (ARCH-137) and the Linux GUI's image decoding; its patent grant beside its licence |
| **MPL-2.0** | Mozilla CA roots (data) | Generated, compiled in; daemon and every client. File-level copyleft |
| **Public Domain** | The U.S. Copyright Office's Circular 1 (a PDF) | Committed, the nightly suite's test data; never shipped |
| **Public Domain** | SQLite | Compiled in, **daemon only** — no client links it (ARCH-88) |
| **LGPL-2.1** | libsecret, glib (GIO), glibc (resolv/pthreads) | Dynamically linked; libsecret and GIO required by the Linux GUI, optional for the TUI — LGPL satisfied by dynamic linking |
| **FreeType License (BSD-style)** | FreeType | System package, dynamically linked; Linux GUI only (dual-licensed with GPL-2.0; we use the FTL) |
| **MIT** | HarfBuzz, fontconfig (HPND-style), libpipewire | System packages, dynamically linked; Linux GUI only |
| **Unicode license** | utf8proc bundled data tables | Alongside utf8proc's MIT code |
| **Apache-2.0 WITH LLVM-exception** | llvm-mingw | Toolchain runtime; static in the Windows clients; the exception waives binary attribution |
| **GPL-3.0 with GCC Runtime Library Exception** | libgcc | Toolchain runtime of every Linux build, the release's included; the exception permits linking it into the daemon |

**Bottom line:** every third-party dependency in the shipped daemon and TUI, and
in the Linux GUI built from source, is
permissively licensed (MIT, BSD, Apache-2.0, CC0, ISC, zlib, the FreeType
License, Public Domain, plus dynamic LGPL), except the CA roots' data under MPL-2.0, a file-level
copyleft; all of them are compatible with the AGPL-3.0-or-later terms our own code carries.
No third-party AGPL code exists anywhere in the build.

## Read, not vendored

OpenSMTPD and Mox were read while the mail code was written (`mime.c`, `imap.c`,
`email.smtp.c`), as references for how real mail is malformed. No code of theirs is in
the tree.
