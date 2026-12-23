# OpenChime — Structure

OpenChime is laid out by **the Pitchfork Layout (PFL)**, revision cxx-pflR1
([spec](https://github.com/vector-of-bool/pitchfork/blob/develop/data/spec.bs)).
Where PFL leaves a choice open, this document makes it; a rule that cites a
PFL anchor is PFL's, and every other rule is OpenChime's own. The rules govern
what is committed and, in §7, what the build writes. Every rule is strict: a
file that does not fit one is in the wrong place or has the wrong name.

## 1. Root files

The root holds these files and no others (PFL #intro.files):

| File | Role |
|---|---|
| `README.md` | what OpenChime is, and a pointer to [`docs/OVERVIEW.md`](./OVERVIEW.md) |
| `LICENSE` | the licence, plain text |
| `Makefile` | the build system's entry point ([MAKE.md](MAKE.md)) |
| `Dockerfile` | the container image's build |
| `.gitignore`, `.gitattributes`, `.github/`, `.githooks/` | tool-support files |

Every other document, the licensing notes and contribution terms included,
belongs in `docs/`.

## 2. Root directories

The root holds these directories and no others, besides the tool-support
directories of §1 (PFL #intro.dirs, #tld). Each is the only place its purpose
may be served.

| Directory | Holds | PFL anchor |
|---|---|---|
| `build/` | everything the build writes; never committed | `#tld.build` |
| `libs/` | the submodules: every program and every library (§3) | `#tld.libs` |
| `tests/` | the project's suites (§6) | `#tld.tests` |
| `data/` | files that are not code and belong to no one submodule; reserved, none yet (a submodule's own are in its `data/`, §3) | `#tld.data` |
| `external/` | other people's projects, embedded unchanged | `#tld.external` |
| `tools/` | development scripts and programs: the make fragments, build, packaging and release scripts | `#tld.tools` |
| `docs/` | the documentation (§9) | `#tld.docs` |
| `examples/` | example code; reserved, none yet | `#tld.examples` |
| `extras/` | optional submodules outside the default build; reserved, none yet | `#tld.extras` |

There is no top-level `src/` or `include/`: a project with `libs/` has neither
(PFL #tld.libs, #submod.libs).

## 3. Submodules: `libs/<name>/`

OpenChime is divided into submodules (PFL #submod): each program and each library is
one, and nothing else is. A submodule is not a project of its own: it is built,
versioned and released with OpenChime, and has no submodules inside it.

```
libs/<name>/
  src/<namespace>/   its sources and headers (§4)
  tests/             its own tests, in a self-contained library only (§6.2)
  data/              data it reads at run time or compiles in: models, tables, the web page, the web widget, icons
  docs/              its own documentation, where it has any
  examples/          its examples, where it has any
```

A submodule holds nothing else.

**The submodules:**

| Submodule | Namespace | Holds |
|---|---|---|
| **Libraries every program uses** | | |
| `ocwire` | `ocw` | the wire protocol: the frame codec and reassembly, central's API paths, the build id, token scopes |
| `ocnet` | `ocn` | sockets and TLS |
| `ocsys` | `ocs` | the clock, threads, portability |
| `occrypt` | `ocx` | end-to-end cryptography: HPKE, SFrame, Noise, the Double Ratchet |
| `octext` | `oct` | message text rules: formatting, snippets, mentions, links, search queries, speech text, actions, to-dos, the notify rule |
| `ocmedia` | `ocm` | media formats and codecs: the MP4 profile, the video frame, Opus and VP9 |
| **Libraries the clients use** | | |
| `ocapp` | `oca` | the app-core: the facade, model, network thread, events, queues, store, workspace lookup, sign-in, links, completion, private DMs, call signalling |
| `ocav` | `ocv` | audio and video devices: capture, playback, echo processing, recording and playing video messages |
| `occall` | `occ` | a call's media engine: the jitter buffer, screen and camera packets |
| `ocvoice` | `ocvo` | voice input: dictation and utterance segmenting |
| `ocplat` | `ocp` | operating-system services: the credential store, notifications, feedback, icons |
| **Self-contained libraries** | | |
| `nnkit` | `nn` | neural-network kernels |
| `ttskit` | `tts` | read-aloud's pronunciation and voice |
| `sttkit` | `stt` | voice input's recognizer |
| `segkit` | `sg` | the person in a camera's picture, told from the room, and the background blur |
| `sumkit` | `sk` | the summary engine |
| `pdfkit` | `pk` | the PDF renderer |
| `wasmkit` | `wk` | WebAssembly apps run under limits, on WAMR |
| `pykit` | `pyk` | Python apps run under limits, on MicroPython |
| `sdltext` | `st` | text layout for the graphical client |
| `tuikit` | `tk` | the terminal widget toolkit |
| **Programs** | | |
| `openchimed` | `ocd` | the daemon |
| `octui` | `ocui` | the terminal client |
| `ocgui` | `ocg` | the graphical client for Windows, Linux and the browser, with its drawing layer and platform code |

**A self-contained library** depends on no other submodule but another
self-contained library.

**Dependencies** run one way: a program depends on libraries, a library on
other libraries and `external/`, never on a program, and never in a cycle
(PFL #intro.bg.coherence). Each library is one linkable result with one public include tree
(PFL #libraries).

**A program** has exactly one `main()`, in `src/<namespace>/main.c`. Nothing
outside a program's submodule has a `main()`, except a test runner (§6) and a
development program in `tools/` (§10).

## 4. Sources: `libs/<name>/src/`

**Header placement is merged** (PFL #src.header-placement.merged): a component's header and source
are siblings in `src/`. There is no `include/`.

**A physical component** is one header and one source file with the same stem
(PFL #intro.bg.component): `protocol.h` and `protocol.c`. It holds one logical component,
and one logical component is never spread over two. A component that is only
declarations -- types, constants, inline functions, or an interface other
components implement (`ocs/port.h`, `ocd/sum_engine.h`) -- is its header
alone. A source with no header of its own is a part of the component whose
header it implements (below). The one exception is a program's `main.c` (§3),
which has no header. Components depend on each other without cycles.

**Every source has a qualified path** (PFL #src.layout): `src/` holds one directory,
the submodule's namespace, and every source is inside it:
`libs/ocwire/src/ocw/protocol.c`. No source sits in the root of `src/`, and no
file that is not source sits below it, generated or not.

**A source split in parts** keeps the component's stem and adds a part after a
dot: `richtext.c`, `richtext.lexer.c`. A header may be a part too, where a
part of the component is an interface of its own that other submodules use
(`sttkit.model.h`, the recognizer's model for the daemon's checks). What a component's parts share and nothing
else uses is in its private header, `<stem>.priv.h` (`dbwriter.priv.h`), which
only that component's own parts and the suites that test it include: no other
component, and never a header. Its functions and variables are global, so they carry the submodule's
prefix and the component's stem, or a short form of it (`ocd_dbw_`, `ocd_nl_`);
its types and macros, which nothing outside the submodule sees, need none.

**Platform code** lives in the component it implements, one source per
platform, its part naming the platform: `platform.win32.c`,
`platform.linux.c`, `platform.web.c`. The platform parts are these five and no
others: `linux`, `win32`, `web`, `native` (the platforms that are not the web)
and `none` (no platform's services: what the test builds take). A part may have
platform sources of its own, `<stem>.<part>.<platform>.c`; no name has more
than two parts. The build compiles the one for its target. Where more than one
fits, a test build takes `none`; otherwise the build takes the platform's own
(`linux`, `win32` or `web`), and `native` where the component has no source of
the platform's own.

**A submodule's public interface varies only by its target platform** (PFL #libraries):
no build switch, and no presence or absence of other software, changes it. The
exceptions are what tests drive and the shipped code must not have. The test
seams, what a test drives the code through ([WRITING-TESTS.md](./details/WRITING-TESTS.md) §3), are declared only under
`OC_TEST_SEAMS`, which only the test builds set, and have `_seam` in their names.
The harness, what the nightly suite drives a program through, is declared only
under `OC_HARNESS`, which only the harness build sets, and has `_harness` in its
names.

## 5. Names

- **Files and directories** in `libs/`, `tests/` and `tools/` are lowercase:
  letters, digits and `_`, with `.` only to separate a stem from a part, a part
  from a platform part, or a name from its extension. No spaces, no hyphens, no capitals. Root files are
  named by §1 and documents by §9; `external/` (§8) and the tool-support
  directories `.github/` and `.githooks/` are outside this rule. The one
  exception is a name an outside format fixes, which keeps the form the format requires: the MSIX
  package's `AppxManifest.xml` and its logo assets
  (`tools/packaging/windows/msix/`), the freedesktop application ID's files
  (`io.openchime.OpenChime.*`, `tools/packaging/linux_client/`), and a
  language's data directory, named by its BCP 47 tag (`en-US`), which the
  daemon looks up by that tag.
- **A source's stem** is the name of the logical component it holds (PFL #src.layout).
- **Header guards** are the header's path under `src/`, in capitals, with `/`
  and `.` as `_`: `ocw/protocol.h` → `OCW_PROTOCOL_H`. `#pragma once` is not used.
- **Symbols** carry their submodule's namespace as a prefix, which is C's
  stand-in for a namespace (PFL #src.layout):

| Kind | Form | Example |
|---|---|---|
| public function | `<ns>_<object>_<action>` | `ocw_frame_parse` |
| public type | `<ns>_<name>`, no `_t` suffix | `ocm_frame` |
| public macro, enum constant | `<NS>_<NAME>` | `OCW_MSG_SEND` |
| public constant data | `const`, `<ns>_<name>` | `ocn_ca_roots_pem` |
| file-local function, type, variable | `static`, no prefix | `parse_header` |
| file-local variable that outlives a call | `static`, `g_<name>` | `g_store` |

- **Nothing is global that is not public**: a symbol no header declares is
  `static`.
- **No header declares a variable that is not `const`**, except a component's
  private header (§4): state is `static` in its source and reached through
  functions.

## 6. Tests

Each suite is one folder; each job that runs them is one make command
([MAKE.md](MAKE.md), [TESTING.md](details/TESTING.md) §1):

| Suite | Runs in |
|---|---|
| test | `make test` (before every push, and on every pull request); `make test-rc`; under the sanitizers in `make test-rc` (the threaded suites) and `make test-nightly` |
| nightly | `make test-rc`: the end-to-end proof, the harness builds of the daemon and the graphical client driven as programs against baseline frames |
| fuzzing | `make test-rc`, over the inputs already known; `make test-nightly`, five hours a harness: coverage-guided fuzzing |

Test placement is separate (PFL #src.tests.separate): tests are in a `tests/` directory,
never beside the code.

### 6.1 The project's tests: `tests/`

```
tests/
  test/      the test suite
  nightly/   the nightly suite
  fuzzing/   the fuzzing suite
```

`tests/` holds these three and nothing else (OpenChime's rule; PFL leaves
`tests/` open). In `test/` and `nightly/`: one C file per suite, named for it,
defining `int run_<suite>_tests(void)`; `main.c`, the runner; the helpers; and
`data/`. In `fuzzing/`: one C file per harness, named for it; the helpers;
`<harness>.dict` for each dictionary; and `crashes/<harness>/`. No `data/` holds
a baseline of the end-to-end proof (a frame, its tree or a manifest): it is
kept in the bucket ([TESTING.md](details/TESTING.md) §2.2c). The test
suites, the project's and the self-contained libraries' (§6.2), build into
one binary, `build/tests`, and the nightly suites
into `build/tests-nightly`; each fuzzing harness builds into its own,
`build/fuzz/<harness>`. Only the project's `test/` and `nightly/` have a
runner.

### 6.2 A self-contained library's tests: `libs/<name>/tests/`

A self-contained library's tests (§3) are in its own `tests/`, split by suite
as in §6.1 (`tests/test/`, `tests/nightly/`, `tests/fuzzing/`), each present
only when it has suites of that kind, and run by the suite's make command with
the project's. Its tests are the suites whose code under test is that library
alone. Every other suite is in the project's `tests/`: no other submodule has a
`tests/`.

### 6.3 Every test

- **Self-contained:** everything a test folder's suites or harnesses include or
  read, other than the code under test, its data and the system, is in the
  folder; a helper two folders need is copied into each.
- **Helpers are inlined:** `static inline` in a header of the folder, or
  `static` in the suite's own file. A test folder has no `.c` file but its
  suites or harnesses and its runner.
- **A test runs code and checks what it did.** No test reads, searches or
  parses source, configuration or documentation, or inspects compiled code.
- **One suite per file**, named for the suite; a test is a
  `static void test_<what>(void)` in it.

## 7. Build outputs: `build/`

PFL #tld.build:

- Everything the build writes goes in `build/`: objects, binaries, generated
  sources, packages, images, the data a program needs beside it, and what the
  build makes of `external/`.
- `build/` is never committed, and is ignored by `.gitignore`.
- No other root directory holds build results. `_build/` is reserved.
- Its layout is free: a subdirectory per configuration or target is allowed.

## 8. Third-party code: `external/<name>/`

PFL #tld.external:

- One subdirectory per embedded project, named for the project, without its
  version.
- It stays as its upstream has it; it is not edited as part of OpenChime's
  development.
- A subdirectory filled by a tool rather than committed is listed in
  `.gitignore`.
- `external/` holds nothing but those subdirectories.
- Each is listed in [`docs/details/VENDORS.md`](./details/VENDORS.md) with its version, source and
  licence.

## 9. Documentation: `docs/`

PFL #tld.docs leaves the layout open; OpenChime's:

```
docs/
  OVERVIEW.md       the map: what each document holds, and where to look first
  REQUIREMENTS.md   what the product does, as numbered requirements (REQ-N)
  ARCHITECTURE.md   how it is built, as numbered decisions (ARCH-N)
  STRUCTURE.md      this document
  MAKE.md           the make commands
  details/          one document per subject, in depth
  plans/            one document per piece of planned work not yet built
```

`docs/` holds these and nothing else.

- Markdown, one subject per document, with one exception: a format's JSON
  Schema, where the schema is the format's definition, is in `details/` as
  `<format>.schema.json`
  ([app-manifest.schema.json](./details/app-manifest.schema.json)).
- A document's name is `UPPERCASE.md`, words joined by `-` ([`IMAGE-PREVIEWS.md`](./details/IMAGE-PREVIEWS.md)).
- Every document is listed in [`OVERVIEW.md`](./OVERVIEW.md).
- A document cites requirements and decisions by number and other documents by
  relative link, except in [CONFIG.md](./details/CONFIG.md)'s settings
  reference, which is printed by `openchimed --config-reference` as it is; it
  never cites an issue.
- `details/` explains and does not decide: a requirement lives in
  [`REQUIREMENTS.md`](./REQUIREMENTS.md), a decision in [`ARCHITECTURE.md`](./ARCHITECTURE.md).
- A plan leaves `plans/` when it is built.

## 10. Tools: `tools/`

PFL #tld.tools: scripts and programs for developing, building, testing, packaging and
releasing OpenChime. None of them is part of what ships, but for the inputs
`tools/packaging/` packs beside the binaries -- the service unit, the
environment file, the container's entrypoint, the desktop entry and icons.
A tool is named for what it does, in lowercase with `_`.

**A tool is a bash script or a C program** (OpenChime's rule). No tool is
written in Python, Perl or another scripting language, and no script calls
one; a script may call the standard Unix tools (`awk`, `sed`, `jq` and the
like).

```
tools/
  common.sh    the helpers the scripts source; never run
  make/        the make fragments the `Makefile` includes, `<concern>.mk`
  build/       the scripts and programs the build runs
  dist/        the checks `make dist` runs on the release's artifacts
  packaging/   builds the packages, and holds the inputs packed beside the binaries
  release/     the release-candidate's and the release's scripts
  nightly/     the scripts of make test-rc and make test-nightly: the replay, the baseline,
               the fuzzing and sanitizer passes, and the filing of what they find
  policy/      the checks on a commit, a pull request and the tree's structure
  gen/         generators: those run by hand, and apispec, the Pulse API's
               description (`build/apispec`), which `make dist PART=api-spec` runs
  manual/      what a person runs by hand: a benchmark, a demo client, a
               check of the toolchains' pins
```

`tools/` holds these and nothing else (OpenChime's rule).
