# OpenChime — Testing Strategy

How OpenChime is tested, and the conventions any new test follows. Recorded as
a decision in [ARCHITECTURE.md](../ARCHITECTURE.md) (ARCH-48).

## 1. The suites

Every test belongs to one of three suites, each one folder
([STRUCTURE.md](../STRUCTURE.md) §6), and runs in one or more of three jobs,
each one make command ([MAKE.md](../MAKE.md)):

| Suite | Folders | What it is |
|---|---|---|
| test | `tests/test/`, `libs/*/tests/test/` | the unit and in-process integration suites |
| nightly | `tests/nightly/` | the end-to-end proof: the harness builds of the daemon and the graphical client driven as programs, against baseline frames (§2.2c) |
| fuzzing | `tests/fuzzing/`, `libs/*/tests/fuzzing/` | the coverage-guided harnesses (§2.2b) |

| Job | Command | Runs | Where | Gate for |
|---|---|---|---|---|
| pull request | `make test-rc PART=<part>`, a job a part; `make test-baseline PART=flows-<n>`, twice | the test suite; every end-to-end flow, its frames captured twice on two runners and the two the same; every harness over its checked-in crashes and the latest corpus, with no new fuzzing; the threaded suites under ThreadSanitizer | every pull request into `staging` (`pr-test.yml`) | a merge |
| release-candidate | `make test-rc PART=<part>`, a job a part | the same, each flow run once and its frames compared with the baseline | the release-candidate (`test.yml`) | the `release-N-rcK` tag |
| nightly | `make test-nightly` | every harness for five hours, and every suite of the test suite under ThreadSanitizer and under AddressSanitizer and UndefinedBehaviorSanitizer (§2.2b) | once a night on `openchime/openchime`'s `main` (`nightly.yml`), one job a shard | nothing |

A suite is found by its folder: every C file in a `test` or `nightly`
folder but the runner (`main.c`) is a suite named for its file, defining
`int run_<suite>_tests(void)`; make writes the runner's table of them
(`suites.inc`). Each folder builds one binary: `build/tests` and
`build/tests-nightly`; the test suite is built twice more, under
ThreadSanitizer (`build/tests-tsan`) and under AddressSanitizer and
UndefinedBehaviorSanitizer (`build/tests-asan`), which `make test-rc` (the
threaded suites) and `make test-nightly` (every suite) run. Every harness in `tests/fuzzing/` and
`libs/*/tests/fuzzing/` is its own libFuzzer
binary, `build/fuzz/<harness>`, with `tests/fuzzing/<harness>.dict` as its
dictionary when there is one.
A runner given suite names as arguments (`build/tests ioloop netloop`) runs
those alone, and refuses a name that is no suite; `make test-rc` runs its
threaded suites that way.

Beside them, one thing is not a suite: **the release's artifacts** -- the
daemon's packages, the image, the Windows installers, the Linux client's
packages -- are built and checked by `make dist PART=<part>` in the
release-candidate (§4); it runs anywhere its tools are installed. That is how a release is built, not a test of
a change.

**The tests run on GitHub's runner.** No test is run on a person's machine to
prove a change, and none is asked for before a push: the pre-push hook asks for
a `make build` of the tree it pushes (`tools/build/tested_tree.sh`), so a
compile error is found before anything is billed, and the pull request runs
everything else. The workflows call one definition of the suite,
`.github/workflows/suite.yml`: its `build` job builds the commit once
(`make build build/tests-tsan`) and hands the build to the others, which build
nothing and each run one part on a runner of its own:

| Part | Runs |
|---|---|
| `unit` | `build/tests` |
| `pdf` | the PDF comparison |
| `flows-1` … `flows-8` | the suites of `build/tests-nightly`, each in exactly one group (`FLOWS_<n>`, `tools/make/tests.mk`; make stops when one is in none or in two) |
| `replay` | every harness once over its checked-in crashes and the corpus the public nightly last grew (`tools/nightly/restore.sh`, `tools/nightly/replay.sh`, `-runs=0`: no new fuzzing, so the same tree gives the same result) |
| `threads` | `build/tests-tsan` over the suites that drive threads of their own (`ioloop`, `netloop`, `dbwriter`, `client_core`, `xferpool`, `authpool`, `tts_worker`) |

**Nothing has a limit.** No test, no runner, no make target and no job or step
of the suite has a timeout. A test acts, waits for the event itself, and looks
once (§2.3); one that is broken waits until somebody stops it, and the last line
of its log is where it waits. GitHub's own limit on a job, which cannot be
turned off, is the only one there is.
Each test of the test suite drives the code's steps on its own thread with the
clock held at a fixed instant and moved by the test (§2.3,
[WRITING-TESTS.md](WRITING-TESTS.md)), so no suite sits out a timer in real time.

A pull request also runs `pr-policy.yml`'s policy checks (the title, the
attribution scan, the issue references, the tree's layout). No test runs in a
release or in a promotion.

**A documentation-only change is the one exception.** A branch whose every
change is documentation (`tools/policy/docs_only.sh`, the one rule) may be
pushed without a build: the pre-push hook lets it through, `pr-test`
passes it at its first job without running the suite, and `pr-policy` still
checks it. Once merged, `promote.yml` can put it on `main`
without a release.

**`make test-rc`** runs every part one after another; with `PART=<part>`, that
one alone, over what is already built. Every selection is fixed in
`tools/make/tests.mk`. The flows compare with the baseline captured for the
commit or its newest captured ancestor (`tools/nightly/baseline.sh fetch`).

**`make test-nightly`** runs the nightly's shards (`make test-nightly
SHARD=list` names them): each harness for five hours from the corpus the last
night grew, seeded by `build/fuzz-seeds` when there is none
(`tools/nightly/fuzz.sh`, §2.2b), and the two sanitizer passes, `threads` and
`memory`: every suite of the test suite under ThreadSanitizer
(`build/tests-tsan`) and under AddressSanitizer and UndefinedBehaviorSanitizer
(`build/tests-asan`) (`tools/nightly/sanitizer.sh`). Each shard seals what it
found (`tools/nightly/seal.sh`) and exits 0 either way. `SHARD=<shard>` runs one,
as the nightly's jobs do; with none, every harness runs at once on one core
each, then both sanitizer passes.

**`make test-baseline`** captures frames (§2.2c), only on the runner: `PART=flows-<n>`
one group's, which a pull request does twice to compare the two, and `PART=merge`
puts the groups together and uploads them as the commit's baseline, only in
`test-baseline.yml`.

**After a release publishes**, `release.yml` verifies what it published
(`tools/release/smoke.sh`, every check in `tools/release/smoke/`). That is
release verification, not a suite: it checks a publication, not a change.

**Manual harnesses** live in `tools/manual/` and are run by hand, never by a
suite: the capacity benchmark
(`tools/manual/bench.sh`) and the toolchain check (`tools/manual/toolchains.sh`).

### Levels

A behaviour is tested at the lowest level that can actually observe it:

- **Unit and in-process integration** — the suites of `build/tests`: pure
  logic (the frame codec, migration runner, idempotency/dedup bookkeeping,
  rate limiter, the protocol state machine), and the event loop and the
  headless client app-core, each driven a step at a time on the test's thread
  through its test seam (§2).
- **Black-box integration** — the whole daemon running as a process,
  exercised over its real wire protocol against its real SQLite path (§3):
  the deployed image, TLS termination and the protocol vertical end to end.
  Off-box backup is a deployment concern (ARCH-3), but the replicator the
  image carries for it is exercised by `make dist PART=image` (§3.2).

Codec edge cases belong in unit tests; "two clients see each other's messages
in order" belongs in integration.

**Coverage.** The unit suites cover the codec, framebuf, migrations,
auth/JWT/roles/rate-limiting, the DB-writer handlers, storage/maintenance,
enrollment, push, and the shared @mention scanner (`test_mention` —
deliberately its own suite because the daemon and every client link that one
implementation, ARCH-89), the message-formatting parser (`test_richtext`,
REQ-220/ARCH-100 — same reasoning one level down: both frontends render from
that one parser, and its edge cases are where a dialect eats text somebody
meant literally; tables included), the table grid and its conversions
(`test_table`), the shared URL scanner (`test_url` — the address-boundary
rules the client autolinks by and the daemon unfurls by, shared for the same
reason), the unfurl fetcher's pure halves (`test_unfurl` — the SSRF gate's
per-address verdict, the HTML title/description scan, and the block-page
refusal), and the shared notify evaluator, plus in-process integration suites:
the event loop through its test seam over an inline writer (`netloop`), the
I/O loop stepped over socket pairs (`ioloop`), TLS with both ends on one
thread (`tls`), and the headless client app-core on a stepped connection, the
test playing the daemon (`client_core`) —
all compiled into one `build/tests` binary. The codec and the other parsers
are fuzzed by coverage-guided libFuzzer harnesses in the nightly suite
(§2.2b). A concurrency load test
(`tools/manual/bench_load.c`, driven by `tools/manual/bench.sh`) rounds it out, by hand
(§5).

### Prerequisites

**`make build` and `make test`** (Linux, x86-64): a C compiler (`cc`),
`make`, `cmake` 3.28+ (SDL3's own builds), `nasm` (libvpx's assembly), `curl`
and `xz` (the pinned toolchains: Emscripten for the web client, llvm-mingw for
the Windows clients) and `python3` (Emscripten is written in it); `jq` and `unzip` (the
nightly scripts); and for the Linux GUI the development packages of FreeType,
HarfBuzz, fontconfig, GLib, libsecret and libpipewire, the X11, Wayland,
xkbcommon, EGL, OpenGL and libdecor headers SDL3's Linux build needs, and the
DejaVu fonts ([DEVELOPMENT.md](./DEVELOPMENT.md), "The Linux GUI", names the
Ubuntu packages). The vendored libraries, the toolchains and the speech models
fetch or build themselves on first use (`tools/build/*.sh`,
`tools/make/deps.mk`).
A check that cannot run for want of
something on this list says so on a `SKIP` line, and a `SKIP` is a failure,
everywhere. `gdb` is optional and makes a crash print every
thread's stack.

**`make dist`** runs in the release-candidate, and anywhere its tools are
installed; the workflows install them: for the Linux client's
packages gcc 12 and Ubuntu's gcc 12 cross compiler for arm64, `flatpak` and
`ostree`, `desktop-file-validate` (`desktop-file-utils`), `appstreamcli`
(`appstream`), `rpm` and `cpio`, with the Freedesktop SDK and the Ubuntu
arm64 sysroot, which the build fetches pinned ([VENDORS.md](./VENDORS.md) §2); and for the
other artifacts `podman`, `buildah`, `rpm`, `cpio`, `nsis`,
and clang and the pinned CMake `tools/build/makemsix.sh` fetches.

**`make test-rc`** needs, beyond `make build`'s, a clang with libFuzzer and the
sanitizer runtimes (`libclang-rt-18-dev`), `setarch`, Chrome or Chromium,
which the workflow's runner image carries, `gh` signed in (the public
nightly's corpora) and rclone with an `oc-baseline` remote whose root is the
bucket that holds `baseline/` (§2.2c). **`make test-nightly`** needs the same
clang, `setarch` and `age` (§2.2b). **`make test-baseline`** needs Chrome or
Chromium and the same rclone remote.

### One build at a time

- **One build at a time.** The `Makefile` makes whatever goals were asked for
  in one make that holds `build/.lock` (`flock`) while it runs. A second
  make, in the same checkout, waits for the first to end. A dry run
  (`make -n`) takes no lock.
- **Compiles in parallel, suites one at a time.** Make runs as many recipes at
  once as `tools/build/jobs.sh` says: the smaller of the CPUs and the memory
  in whole GiB, at least 1. A `-j` on the command line wins. Every script under
  `tools/build/` gives the library it builds the same count, and so does
  Emscripten (`EMCC_CORES`). The suites run one after another, in one process.
- **Everything under `build/`.** Nothing the build or a suite writes is
  outside `build/`; the suite's jobs fail when `git status` shows a change after
  them. `make clean` removes everything but `build/deps/` (the
  toolchains and the vendored builds) and the compiled speech models
  (`build/tts/`, `build/stt/`).

---

## 2. The test binary: unit and in-process suites

### 2.1 Convention

- A suite is one C file, `tests/<suite folder>/<suite>.c` or
  `libs/<name>/tests/<suite folder>/<suite>.c` ([STRUCTURE.md](../STRUCTURE.md) §6), exposing one
  entry point, `int run_<suite>_tests(void)`, which runs its tests and returns
  its failure count; a test is a `static void test_<what>(void)` in it,
  written as [WRITING-TESTS.md](WRITING-TESTS.md) says. The
  folder's runner, `main.c`, calls every suite in the table make writes
  (`suites.inc`), sums, prints each suite's time, and exits non-zero on a
  failure. Adding a suite is adding its file.
- Each folder builds one binary, which runs in **development mode** (it sets
  `OPENCHIME_MODE=development` for itself, [CONFIG.md](./CONFIG.md) "Mode"): the suites set
  the development inputs, which no other mode reads. A sign-in is the token
  the daemon's page ends in, minted from the writer without the page
  (`ocd_dbwriter_seam_mint_token`, `oc_test_mint_signin` in `testsignin.h`),
  or the page itself where the password is what is tested. The suites exercise
  public APIs: the binary links the submodules' archives
  (`build/<flavour>/lib/`) and the linker takes what is used; no suite
  `#include`s a `.c`.
- Platform code that cannot run on the build host (sdltext's DirectWrite
  backend, ARCH-106, and the Windows platform layer) has no suite: `make build`
  cross-compiles it with the client, and the Windows client is tested by
  hand. A suite links the platform's `none` part where one exists
  (`osnotify.none.c`), else its `linux` part.
- A single hand-rolled `CHECK` macro, no framework, in each folder's
  `check.h`:

  ```c
  #define CHECK(cond)                                                    \
      do {                                                               \
          if (!(cond)) {                                                 \
              printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
              failures++;                                                \
          }                                                              \
      } while (0)
  ```

- **Self-contained folders.** Everything a folder's suites include, besides
  the code under test and the system, is in the folder; a helper two folders
  need is copied into each. Helpers are `static inline` in a header of the
  folder, or `static` in the suite's own file: a test folder has no `.c` file
  but its suites and its runner.
- Compiled `-O0 -g` (debuggable), but the speech kits, which the suites run
  over real models, `-O2`. A non-zero exit fails the suite.

No external test dependency is vendored: the whole harness is each folder's
`check.h` (the `CHECK` macro, `SKIP`, the fixed instant a test holds the
clock at, and, in the nightly folder only, the waits) and `testenv.h`.

### 2.2 What the unit suites cover

- **Frame codec** ([PROTOCOL.md](./PROTOCOL.md) §2, §7) — the first and most
  important unit target:
  - encode→decode round-trips for every v1 frame (§9 registry);
  - the primitive encoders (`u8/16/32/64`, `str`, `lstr`, `bytes`, `idem`),
    including empty strings and max-length values;
  - boundary sizes: a body at exactly `MAX_BODY_SIZE`, a frame at exactly
    `MAX_FRAME_SIZE`, and rejection one byte over each;
  - malformed input: a `length` shorter than the header requires, a truncated
    payload, a `str`/`lstr` whose declared length overruns the buffer, an
    unknown `msg_type`, a frame whose `version` differs from the negotiated
    one;
  - version-negotiation math (§3): overlapping ranges pick
    `min(server_max, client_max)`; disjoint ranges yield the correct
    `VERSION_TOO_OLD` vs `VERSION_TOO_NEW` outcome.
- **The blob cache in front of S3** (`test_blob_cache`, ARCH-70) — against a
  fake S3 store in process, behind the S3 backend's dialer, that holds many
  objects, lists them a page at a time and fails every request on command, the
  cache's uploader making its passes when the test steps it on a held clock:
  an upload accepted while the store is down, readable from disk, and sent
  once it is back; failures counted and retried
  with a wait that grows; a read fetched into the cache on a miss and served
  from it after; a missing object told apart from an unreachable store; a
  delete made while the store is down reaching it later; eviction down to a
  budget that never takes a blob the store does not have; a read and a write
  with no room on the disk going to the store directly; blobs already on disk
  sent once to a newly given store and not again; the queue surviving a
  restart; and the sweep deleting only old objects no row names, under the
  store's own prefix, across several listing pages.
- **Frame reassembler** (`framebuf`, ARCH-9) — feeding a frame one byte at a
  time yields nothing until complete; two frames in one push come out in order;
  a frame split across pushes reassembles; bad/oversized lengths error rather
  than buffer forever.
- **Migration runner** (ARCH-27) — applying migrations against an empty
  `schema_version`, resuming a partially-migrated DB, and refusing to skip or
  reorder. The **database writer** (`dbwriter`), run inline on the test's
  thread, is tested for migrate-on-boot, clean start/stop, and its AUTH/SEND
  job processing (user upsert, monotonic ids, idempotent replay, membership
  gate, broadcast fan-out list) driven directly through the job queue. The
  **event loop** (`netloop`) is tested end-to-end through its test seam, its
  real dispatch over an inline writer on the test's thread: connections of the
  seam sign in, one `SEND`s, and the members receive the `BROADCAST` while the
  sender is acked; and a later connection's `BACKFILL_REQUEST` is answered with
  the messages it missed, in order.
- **Idempotency + dedup** (ARCH-44/45) — a repeated `(channel, token)` returns
  the original id without a second insert; the client high-water mark
  suppresses a `message_id` at or below the mark.
- **The HTTP stack** (ARCH-32, `tests/test/http.c` and `tests/test/ioloop.c`) —
  parsing over picohttpparser: request line, headers, body framing, partial
  input, and what is refused (a chunked body, two `Content-Length`s that
  disagree, a length that is not a number, a head over 8 KiB or 32 headers); the
  router (exact and prefix paths, the query ignored, `404`, `405`, a fallback, a
  named path beating the fallback); the response writer. Through the I/O
  loop, started with no threads and stepped on the test's thread
  (`ocd_ioloop_step`) over socket pairs: a request for the loop's route sent
  in pieces is reported once, whole; a static route and every refusal (`400`,
  `404`, `405`, `413` before the body is sent, and `408` for a request not
  whole by its deadline on the held clock) are answered there and never
  reported; a second request on the connection gets nothing; a plaintext
  socket is served its own site. Each guard — the timeout sweep, the per-listener site, the body
  limit, the chunked refusal, the one-request cut, the `405`, the per-address
  cap on the health port, the disagreeing lengths, the head cap — was shown to
  fail its test when reverted.
- **Video message media** (ARCH-110) — `tests/test/mp4.c`: the MP4 writer
  and reader round-trip a video message's two tracks and a read-aloud render's
  audio alone, over fake samples; the reader under mutation is the fuzzing
  suite's `mp4` harness. `tests/test/video_media.c` covers the protocol and
  daemon side. No suite runs the VP9 and Opus codecs, the recorder or the
  player.
- **Export of a video message** (ARCH-135) — in `make test`,
  `tests/test/export.c`: the H.264 + MP3 writer's layout, parameter sets, sync
  samples, offsets and audio edit; the render, with stub codecs, reading a source
  once front to back and handing every sample over in file order, and stopping
  cleanly when cancelled or when a read fails; the worker's read-aloud gate,
  joining of duplicate requests, three requests a person, order, keys and the
  temporary files it never leaves; and the cache's refusals, hits by version,
  reclaim first under pressure and with its video. The `netloop` suite's export
  tests (`test_export_off`, `test_export_no_codecs`, `test_export_stub`, also
  in `make test`) each run a daemon of their own through the seam, with export
  off, on without codecs, and on with the stub, the export worker stepped on
  the test's thread: the capability, the refusal by name with the connection
  kept, and the copy streamed byte for byte. No suite exports with the real
  codecs.
- **A call's recording** ([CALLS.md](./CALLS.md) §8, ARCH-136) — in `make test`,
  `tests/test/callrec.c`: a spool written as the Recorder writes one, made into a
  recording with stub codecs and read back — the voices mixed, each where it was
  said (after a silence, and after a device counted its frames afresh), the
  speaker large and the others in the strip, a shared screen large while shared;
  a cancelled, a damaged, an empty and an over-long spool; the file-backed MP4
  writer byte for byte against the in-memory one; and the worker storing the
  recording under its key, removing the spool, and finishing on its next start one
  it was stopped in the middle of. `tests/test/dbwriter.c`: a recording made (an
  attachment of the call's chat with its media row and digest, and the message
  carrying it) and failed, the list a start resumes, and the retention.
  `tests/test/netloop.c`: the Recorder joining and leaving at a new epoch, the
  row, spool and timeline (`test_call_recording`), and the call history, a
  call's page, and a transcript found by search and deleted by an admin
  (`test_call_history`), through the daemon's seam. No suite records a call
  with real media or reads the call history and page through the client core.
- **Screen recording** (REQ-162) — no suite records the screen. The echo
  canceller it relies on is measured in the ERLE harness (`tests/test/voice.c`)
  at 48 kHz on the same rooms as voice input's.
- **The speech kernels** (nnkit, [TTSKIT.md](./TTSKIT.md) §5b, [STTKIT.md](./STTKIT.md) §4) — `libs/nnkit/tests/test/nnkit.c`,
  each kernel read-aloud's and voice input's models run on
  against a naive version of its operator on random inputs.
- **Read-aloud's voice** (ARCH-111, [TTSKIT.md](./TTSKIT.md) §9) — `libs/ttskit/tests/test/ttskit.c`: the duration rounding and the token-to-frame
  alignment, `voice.bin`'s loader on a file built byte by byte (a wrong magic,
  version or length refused), its converter on a small model built in the
  upstream formats, and the committed `libs/ttskit/data/voice.bin` loading with every
  voice and refused when damaged; and the guesser agreeing with Phonetisaurus
  on the first 200 words of `libs/ttskit/tests/test/data/ttskit_guess_ref.txt`, every one.
  `tests/test/voice.c`'s `voice` suite renders one fixture, `short_m`, from the
  committed `voice.bin` with the noise off: the reference's sample count and at
  least 40 dB SNR. The engines' sources (nnkit, ttskit, sttkit) are compiled
  `-O2 -g` in the test binary, the rest `-O0 -g`, so these checks take
  seconds.

  **The references** -- read-aloud's six sentences in two voices
  (`tests/test/data/voice/`: their token ids and the reference's raw output
  with the noise on and off), the guesser's 3,010 words against Phonetisaurus
  (`libs/ttskit/tests/test/data/ttskit_guess_ref.txt`) and voice input's seven
  utterances (`libs/sttkit/tests/test/data/recognizer/`) -- were made once,
  before the engines they were made with were withdrawn; they cannot be made
  again, and the committed files are the reference. The test suite checks the
  engines against one fixture each; no suite sweeps every fixture.
- **Voice input** (ARCH-112) — `tests/test/voice.c`: the segmenter over
  synthetic voiced sound with known pauses (free talk, the cap, push to talk) and
  the ERLE harness ([AUDIO.md](./AUDIO.md) §6.4: converged, 100 ppm drift, double-talk);
  `tests/test/stt.c`: spoken mentions and the recognition worker against a stub
  engine (order, a full queue, idle release); `libs/sttkit/tests/test/sttkit.c`: the tokenizer and the token ceiling, `recognizer.bin`'s loader on a file
  built from the format's description (a wrong magic, version, length or shape, or
  a missing tensor, refused), the committed file loading, the converter
  refusing what is not the published model, and the committed file hearing one
  fixture, `question_f`, as its nine reference tokens (the references, above);
  `tests/test/protocol.c` round-trips the `STT_*` frames; `netloop` drives
  the daemon's vertical, its recognition worker stepped on the test's thread — the capability and cap at auth; push to talk answered to
  the speaker only; free talk posted through the send path, in order, idempotently,
  refused for a non-member or an archived channel; nothing heard, recognition
  failing, over the cap, a chunk out of order; a segment still being heard when
  its speaker leaves never posted; the per-connection rate; and, in loops of their
  own, voice input turned off and with no engine (as when its data is missing);
  `client_core` (`test_voice_input_frames`, the test playing the daemon) shows
  free talk arriving as `BROADCAST`s with no client `SEND`, push to talk
  returning words and sending nothing, and one microphone owner.
- **Encrypted DMs** ([PRIVATE-DM.md](./PRIVATE-DM.md)), `tests/test/pdm_crypto.c`: the Noise XX handshake
  against the published `Noise_XX_25519_AESGCM_SHA256` vectors (every handshake and
  transport message, the handshake hash), then what vectors do not cover: each altered
  message and a disagreeing prologue fail, turns are enforced; the Double Ratchet, which
  has no published vectors, by its rules: a key per message, a new ratchet key per turn,
  out of order within 256 skipped and refused beyond, replays and used keys refused, an
  altered body or header refused with the session unchanged, another session's message
  refused, and a wiped state all zeros.
  `tests/test/protocol.c` round-trips every `PDM_*` frame and refuses one out of
  size; migration 0063 adds `channels.e2e`.
  `netloop`'s `test_pdm_relay` drives the daemon with raw frames: refused to
  oneself; the opener given `PDM_OPENED` and then the channel's `CHANNEL_INFO`, a DM
  with the peer marked `e2e`; an invitation to each of the peer's devices, taken by
  the first that answers (which is given the channel too) and refused to the others;
  the opener's first ratchet message relayed as `PDM_MSG`; then `SEND`s as in any DM,
  their bodies kept and sent on as given, to the two devices only; a `SEND` from the
  peer's other device refused with `FORBIDDEN` and nothing sent to it, and a third
  person refused; an upload refused with `FORBIDDEN`; the channel list's entry
  flagged `e2e` with no preview; ended, after which a `SEND` is `CHANNEL_ARCHIVED`;
  declined; a new channel each time; and kept for its session while a side is away,
  a fresh sign-in sent nothing of it. `client_core`'s `test_pdm_frames` opens one
  between two stepped clients, the test relaying their frames as the daemon
  would: refused to oneself; nothing on the peer until it accepts; the same
  safety words on both; the channel a DM marked `e2e` on both; text both ways,
  sealed, the sender reading its own; an edit, a reaction and a delete as in
  any DM; closed, nothing sent after it, and forgotten with its text; and a
  declined invitation. `test_pdm_tick` ends a session at its time or message
  limit on the held clock, and not before; `test_device_key` checks the
  credential store's remembered peer keys.
- **Tables** (REQ-220, ARCH-100, [MARKDOWN.md](./MARKDOWN.md) §1a) — `tests/test/richtext.c`'s
  `test_tables` covers what is a table and what is not: the ordinary case with
  every alignment, no outer pipes, no header, short and long rows, `\|`, the
  ends (a blank line, a line with no pipe), a header alone, CRLF, two tables,
  and the refusals -- no separator, mismatched cells, a separator that is not
  dashes, no pipe in the header, a fenced block, a quote or a list, past the
  column limit -- each scanned as text, with no inline span reaching across
  cells. `test_table_cells` covers a cell's spans (emphasis, `<br>` in every
  spelling and nowhere outside a cell, the escaped pipe, no block markers) and
  `test_table_flatten` the one-line excerpt, cut only at a character boundary.
  `tests/test/table.c` round-trips the grid through Markdown (pipes, line breaks,
  alignment, no header, typed markup kept), edits it (rows and columns in and
  out, the header and the last row kept), reads spreadsheet text (Excel's
  quoting; and what is not a table -- one row, one column, ragged rows, code
  indented with tabs) and clipboard HTML (bold by tag and by style, links kept
  only to http(s), entities, line breaks, colspan, comments and styles ignored).
  `tests/test/speakable.c` checks a table is announced with its row count and
  its cells skipped, and `tests/test/client_core.c`'s `test_table_preview` that
  the sidebar preview and a message's one-line text read "Table: N rows × M
  columns".
- **Polls** (REQ-225, ARCH-119) — `tests/test/protocol.c`'s `test_poll_frames`
  round-trips all six frames and refuses an option count past ten, and
  the nightly suite's harnesses fuzz their decoders (§2.2b). `tests/test/dbwriter.c`'s `test_polls`
  covers the writer: a poll posted with its tally read back; one option, an empty
  or oversized one, no question and a past deadline refused; single choice moved,
  refused a second pick and withdrawn; several picks counted, a repeat refused; who
  voted, by option, and refused for an anonymous poll; a vote past the deadline
  refused; an edit by its author changing everything while nobody has voted,
  refused to anyone else and for one option, refused for options or settings once
  someone has voted, the deadline still moved, and closed now so the next vote is
  refused; a vote on an ordinary message refused; a backfill carrying each poll
  with the asker's own selection; a poll in a thread and its list; the poll's rows
  gone with a delete; and a poll refused in an encrypted DM. `tests/test/netloop.c`'s
  `test_poll_vertical` runs it through the event loop's seam: the `polls` capability; `POLL` right after
  the message's `ACTION`; a vote reaching the conversation without the voter's
  selection and the voter with it; a bad vote refused to the voter alone; who
  voted, and an anonymous poll refused; an edit reaching the conversation, and
  refused to someone not its author; a second connection's backfill carrying
  the voter's choice. `tests/test/client_core.c`'s `test_poll_model` folds the
  frames into the model -- the selection kept when a tally arrives without it, the
  poll gone with a tombstone and not brought back by a late tally, the who-voted
  rows for the poll asked about only -- and `test_poll_frames` has the stepped
  client post one, vote and ask who voted, the test answering as the daemon
  does.
- **What a message says to a screen reader** (REQ-269, ARCH-99) —
  `tests/test/spoken.c` (fast) builds a message's spoken name from its parts:
  the defaults reproduce the transcript's two forms exactly, present and
  deleted; each switch on its own adds or removes only its part; reactions in
  the message's order, replies at none, one and many, the text first, nobody
  named read as "someone", and the cut at a small buffer on a whole UTF-8
  character.
- **Calls** (REQ-150–152, REQ-301–306, ARCH-73/113/136) — `tests/test/e2e.c`: SFrame
  against RFC 9605's vectors (every header encoding, suite 0x0004's key, salt and
  ciphertext), HPKE Auth mode against RFC 9180 A.1.3 (the ephemeral, receiver and
  sender keys, the sealed message), then what vectors do not cover — altered
  headers, bodies and tags, another key for the same KID, the replay window,
  another receiver or sender, another info or aad, a low-order key refused.
  `tests/test/call_media.c`: the jitter buffer on a simulated network — steady,
  0–120 ms of jitter with reordering, 10% and 20% loss, bursts, duplicates, DTX
  gaps, a network worse than its ceiling — asserting every frame that arrived is
  played, single losses rebuilt from FEC and the target in bounds; and Opus at
  16 kHz with FEC, concealment and DTX. `netloop`, through the event loop's
  seam with the relay's UDP socket on loopback: a start with
  invitations, the roster with slots, keys and epochs, sealed keys forwarded only
  between participants for the current epoch, the cap, declining, only the
  starter ending, a leave naming another call doing nothing, the missed
  call, one call per connection, a non-member refused, a rejoin's old token
  revoked, and the relay's sweep reported, applied, and told to the swept
  connection; a disconnected participant's seat held (marked away in a new
  epoch, nothing more until the grace), taken back by a join from a new connection in the same call at a new epoch, dropped
  at the grace, and a call whose members all disconnect surviving their return
  and ending at the grace when they do not return, the grace passed on the held
  clock. `test_callsig`: getting back
  into a call, frame by frame with a fake engine and clock — after a reconnect,
  a sweep or a moved path; given up when the call ended, another took its place,
  none was reported, the join was refused, the window passed or three rejoins
  came within it; not after a leave, a quit or a move to another device.
  `client_core`: the device key stored, re-read, upgraded from a version 2
  entry and forgotten on sign-out (`test_device_key`). No suite carries a
  call's real media through the client core.
- **Screen sharing** (REQ-161, ARCH-86/87) — `tests/test/share_media.c`: a sharer
  and a viewer over a simulated network that loses, delays, reorders and
  duplicates in fixed patterns — fragments at the edge sizes, 5% loss recovered by
  NACKs, a whole frame lost and asked for, a frame beyond recovery given up for a
  keyframe, a late joiner's keyframe, the rate's halving, hold, growth, floor and
  ceiling, the size stepping down and back, malformed fragments refused, and a
  camera's stream, ladder and lip sync, on the held media clock with no codec.
  `netloop`: `CALL_SHARE` start, take-over, a stop that is not the sharer's,
  leave and disconnect clearing it, someone outside the call refused, codecs on
  the roster. No suite carries a shared screen through VP9 or through the
  daemon and the relay.
- **IPv6 and address literals** (ARCH-14/54) — `client_core`: every
  literal form (`192.0.2.7`, `:port`, `[v6]`, `[v6]:port`, a bare v6, a zone)
  resolves to its canonical host and port with **the SRV, DNS and `.well-known`
  counters (`oca_resolve_counts`) unmoved**, malformed forms are refused, keys fold
  spellings, and `oca_hostport`, `oca_addr_is_loopback` and
  `oca_workspace_takes_suffix` — the managed suffix beside a bare name or nothing
  typed, never beside an address, a port, a dotted name or `localhost` — hold to
  their tables; the call engine, its names looked up by the test's resolver,
  picks the relay's family IPv4 first and IPv6 when that is all there is
  (`test_call_relay_family`). No suite signs a client in over IPv6.
  `test_audio`: an IPv6 participant relayed beside
  IPv4 ones in one call, where the host has an IPv6 loopback. `test_sock`, with
  the resolver and the connect injected (`ocn_connect_any_ops`): each address
  is tried with its own bound, in the resolver's order, and a name moves on past
  an address that goes nowhere to the one that answers, whichever family comes
  first; a connect that really runs out its bound is not tested.
  `test_url`: `[v6]:port` authorities and the bracketed Host header.
  `test_enroll`: central at a bracketed IPv6 address asked with a bracketed
  Host header, through the outgoing-request hook. `tls`: a certificate naming
  `127.0.0.1` passes for that address, with no SNI sent, and fails for `::1` and
  for a certificate with no IP-address name, while a host name still goes as SNI.
  `test_unfurl`: each IPv6 block the SSRF gate refuses, the embedded IPv4 of a
  6to4 or IPv4-compatible address judged, public controls let through.
  `test_srccount`, `test_dbwriter` and `netloop`: an IPv6 source counts by
  its /64 — sign-in attempts sprayed across one /64 share a limit, and `::1`
  meets the per-address cap on its own key while `127.0.0.1` holds its own.
  `test_proxyproto`: an IPv4-mapped PROXY source is written as its IPv4 address.
  The loopback listener's binding of `[::1]` when IPv4 is refused is not
  tested. The literal check, the bracket parsing, the /64 key, the 6to4
  judgement, the IPv4-first order and the IP-address name
  check were each shown to fail their test when reverted.
- **Rate limiter** (REQ-190/191) and the **connection state machine**
  ([PROTOCOL.md](./PROTOCOL.md) §10) — legal transitions accepted, illegal
  frames rejected with the expected reason code.
- **The Pulse API's description** ([API.md](./API.md) §12) —
  `tests/test/jsonschema.c`: the validator's keywords one by one (each type,
  objects' required and extra fields, items, enum and const, oneOf matching
  exactly one, `$ref` by JSON pointer and a cycle of them refused), the
  keywords it does not check refused, and a document past the parser's
  default token count read with `oct_json_parse_max`.
  `tests/test/webapi.c`'s `test_args_check`: every method declares its
  arguments, and a missing or malformed one is refused with the error the
  method declares for it, an empty value counting as missing.
  `tests/test/apispec.c`: both documents parse, every schema uses only what
  the validator checks, and every method, its scopes (each in the catalog),
  every event of the app catalog and the webhooks' are there; then, on a
  daemon of its own through the loop's test seam, an app holding every scope
  is installed and every method called as its bot on a workspace the calls
  fill, in an order where each finds what it needs, each answer checked
  against its method's schema, each method refused once (a required argument
  left out, or a token that is no one's) and checked against the error's, and
  every argument a handler reads checked against what its method declares; a
  method it has no call for fails it, and the calls are a minute apart on the
  held clock so no posting limit answers one. `tests/test/appflow.c` checks,
  through two test seams, every answer the API gives and everything the app
  is sent, over HTTP delivery, Socket Mode, in JavaScript, in Python and
  in WebAssembly, against the documents, and each run must have checked some of
  both. Requiring a field the daemon does not send was shown to fail the
  `apispec` suite.

### 2.2a When the binary itself crashes

A crash would otherwise leave nothing to work with: the binary's output is block-buffered
into CI's pipe, so the suite that was running goes down with the process, and
there is no backtrace — a crash on CI is knowable only as "Segmentation fault
(core dumped)". `tests/test/main.c` therefore line-buffers its output, names each suite as it
starts it, and handles the fatal signals: a crash prints the signal, the suite,
how far into the run it was, the faulting address, the crashing thread's stack
resolved to file and line by `addr2line`, and — where `gdb` is installed, as it is
on CI — every thread's stack. Then it raises the signal again, so the exit status
is the one it would have been.

`build/tests audio netloop` runs only the suites named, each name matching a
suite's whole name; a name that is no suite is refused, listing the suites.
With none, every suite runs. The suites run **in one process**
(§2.4), so a suite that leaves a fixture switched must put it back, or a later
suite fails somewhere that has nothing to do with the cause.

### 2.2b Fuzzing and the sanitizers

`make test-nightly` (a job a shard: `SHARD=<harness>`, and one for each
sanitizer pass, `SHARD=threads` and `SHARD=memory`) runs once a
night in `.github/workflows/nightly.yml` on `openchime/openchime`'s free
runners against its `main`, what is released. It gates nothing: a finding becomes a private
advisory and an issue (below), fixed like any other. Both write into one
store, `build/nightly-store/`, which the workflow restores from the last
night's Actions artifacts first (`tools/nightly/restore.sh`).

**The harnesses** are the files in `tests/fuzzing/`, each `<harness>.c`
defining `LLVMFuzzerTestOneInput`, built as `build/fuzz/<harness>` under
ASan and UBSan over the daemon's archives compiled for coverage
(`build/fuzz/lib/`); the header of each file says what it fuzzes and what
must hold. A harness's dictionary is `tests/fuzzing/<harness>.dict`, none
where there is no such file. They share one list of decoders,
`tests/fuzzing/fuzz.h`, so a new message type's decoder is added there once,
and its encoder to `tools/nightly/seeds.c`. A new harness is its file.
`make build` builds every harness (it runs none), so one that no longer builds
fails before a push, not in the night.

A harness that takes several inputs reads them with `oc_fuzz_split`
(`tests/fuzzing/fuzz.h`): each part but the last is prefixed by its length, a
big-endian u16.

**A night of one harness** (`tools/nightly/fuzz.sh`): it replays
`tests/fuzzing/crashes/<harness>/` once, so a fixed crash that came back is
found; fuzzes for five hours (`make test-nightly`'s fixed length)
on every core (`-fork`; on one with `--shared`, when every harness runs at
once), from the store's grown
corpus -- seeded by `build/fuzz-seeds` when there is none -- with the
dictionary and a random seed, carrying on past a crash, a timeout or running
out of memory; minimises the grown corpus back into the store (`-merge=1`), so
the next night starts where this one stopped; and appends one line to
`<store>/history/<harness>.jsonl`: the time, the commit, the seed, the inputs
run, the coverage (`cov`, `ft`) and the corpus size. The two sanitizer passes
(`tools/nightly/sanitizer.sh`) each run every suite of the test suite, under
ThreadSanitizer (`build/tests-tsan`, `threads`, with address randomization off)
and under AddressSanitizer and UndefinedBehaviorSanitizer (`build/tests-asan`,
`memory`: a use after free, an overflow, a leak or undefined behaviour fails
it), in one process,
and record pass or fail the same way, in `<store>/history/threads.jsonl` and
`memory.jsonl`.

**Nothing public describes a finding.** A public repository's logs, run
statuses and artifacts are public. So the scripts print the history line's
counts alone, the same whether they found something or not, and exit 0 either
way; every crash input and sanitizer report goes to `<store>/findings/` only;
and the workflow uploads the grown corpus and the history (counts) as
artifacts, kept 90 days, and the findings only sealed: `tools/nightly/seal.sh`
puts them in a tar padded to one fixed size (`NIGHTLY_SEAL_BYTES`, 4 MiB) and
encrypts it with `age` to the recipient in `tools/nightly/nightly.pub`, so the
sealed file is the same size every night. Its private key is a secret of the
private repository alone, where `.github/workflows/nightly-findings.yml` opens
the sealed files and files what they hold ([docs/details/CONTRIBUTING.md](./CONTRIBUTING.md),
"Security"). A lapsed artifact chain, after 90 days without a night, starts
again from the seeds. No corpus is kept in the tree.

**Prerequisites.** A clang with libFuzzer and the sanitizer runtimes: on
Ubuntu, `clang` and `libclang-rt-18-dev` (or the version your clang is). Make
uses `/usr/bin/clang`: the pinned llvm-mingw make puts first on `PATH` has no
Linux runtimes.

**Running one by hand.** The harness itself, `build/fuzz/frame
-dict=tests/fuzzing/frame.dict /tmp/frame`, with a scratch directory (where
libFuzzer writes what it finds; keep it out of the tree), seeded with
`build/fuzz-seeds /tmp/seeds` and `/tmp/seeds/frame`.

**The seeds** are, for the frame harnesses, real frames: `build/fuzz-seeds
<dir>` writes one per encoder in `libs/ocwire/src/ocw/protocol.c` (each over a
zeroed message) and a few streams of them for `framebuf`.
`tests/fuzzing/frame.dict` holds the protocol version and every message type
id. Regenerate the dictionary when the protocol changes.

**The session harness** (`tests/fuzzing/session.c`) fuzzes the session state
machine: a connection's frames through the daemon's own dispatch
(`libs/openchimed/src/ocd/netloop.c`) and the real database writer behind it, before and after
a sign-in, as an owner and as a member. It drives one connection through the
loop's test seam (`ocd_netloop_seam_*`, `libs/openchimed/src/ocd/netloop.h`): the loop's state with
no listening socket and no I/O threads, the peer's bytes cut into frames as
the I/O thread cuts them, and what the loop writes kept rather than sent. A
feed returns once nothing the connection started is outstanding -- the
writer's count of its jobs, which test hooks turn on
(`OPENCHIME_DEV_TEST_HOOKS`) -- waiting on the writer's eventfd, never on a clock (the
transfer pool's jobs run on the caller's thread); the per-turn sweeps, which are timers, are
not run. Each input starts from a fresh copy of one database, made once per
process with an owner and a member who each hold a session. Its first byte
picks the account and where the sign-in goes; the rest is up to eight runs of
bytes (`oc_fuzz_split`). What must hold: no crash; every frame the daemon
writes is whole and read by its type's decoder (`oc_fuzz_decode_server`,
`tests/fuzzing/fuzz.h`); each feed comes back with the connection open or
closed, so a run the writer never answers is a hang libFuzzer reports;
nothing is written to a closed connection; and once the seam and the writer
stop, no thread they started is left. **It starts threads** -- the writer and
its readers -- because the harness is meant to exercise the writer that ships,
not the inline one the test suite drives (`ocd_dbwriter_seam_run`,
[WRITING-TESTS.md](./WRITING-TESTS.md) §3). Its seeds (`build/fuzz-seeds`) are runs of real frames: a sign-in, posting as
each account, a thread reply, a reaction, an edit and a delete, a channel
made by each account, a search, and a connection that never signs in.

**The end-to-end encryption harnesses** fuzz the code that reads bytes another
device controls: a private DM's Noise handshake (`noise`, `libs/occrypt/src/ocx/noise.c`)
and Double Ratchet (`ratchet`, `libs/occrypt/src/ocx/ratchet.c`), and a call's SFrame
packets (`sframe`, `libs/occrypt/src/ocx/sframe.c`) and HPKE-sealed media keys (`hpke`,
`libs/occrypt/src/ocx/hpke.c`). Each drives its code only through its header, as the
peer's side would reach it, from fixed static keys and fixed ephemerals
(`tests/fuzzing/e2e_keys.h`, copied into `tools/nightly/`), never drawn per input, so an input means the same
thing every time; the ratchet's fresh key on a change of speaker is drawn as
in production, since it is made only after a message has authenticated. Each
checks the contract its header states: lengths within the buffers given; a
failed ratchet decryption leaves the state byte for byte as it was and the
plaintext zeroed, a failed transport decryption the counter where it was, a
failed opening its plaintext zeroed; a decoded SFrame header re-encodes to the
same bytes, and a counter marked in the replay window is refused after. Their
corpora are real inputs made with the same keys -- a whole handshake, ratchet
messages in order and out of it, SFrame packets with a counter in the config
byte and one eight bytes long, a sealed media key -- which `build/fuzz-seeds`
checks with the real functions before writing, so every seed gets past the
authentication it is there to reach.

**pdfkit's harnesses** (`libs/pdfkit/tests/fuzzing/`) are `pdfkit_parse` (opening a file and
every object in it), `pdfkit_filters` (each decoder, JBIG2 and JPEG 2000 among them),
`pdfkit_fonts` (TrueType, CFF, Type 1 and CMaps) and `pdfkit_render` (a first page drawn).
They run under small byte and pixel caps and a clock that moves by work done, so an input
takes as long on any machine, and each checks that everything taken was given back. Their
seeds are the suites' own pages. The nightly suite also draws those pages with MuPDF and
PDFium and says where pdfkit stands alone ([PDFKIT.md](./PDFKIT.md) §8); that report gates
nothing.

**A crash.** Reproduce it with `build/fuzz/<harness> <file>`, and minimize it
with `build/fuzz/<harness> -minimize_crash=1 -runs=10000 <file>`. The fix
lands with the minimized input under `tests/fuzzing/crashes/<harness>/` in the
same commit; every night and every release-candidate replays it, so it stays a
regression test. The release-candidate also replays the corpus the nights
grew (`make test-rc`, `tools/nightly/replay.sh`): an input the nightly has kept
that now fails is a regression found before a release, printed in full
since the private repository's logs are private.

### 2.2c The nightly suite

The end-to-end proof, which `make test-rc` runs, proves the product end to end: the daemon and the graphical
client as programs, each started the way it starts for a person or an
operator, driven through every area of the feature list
([FEATURES.md](./FEATURES.md)), with what the screen shows compared exactly
against baseline frames and what the daemon stored, sent, logged or exited with
read back. It is `tests/nightly/`, one binary, `build/tests-nightly`, over the
driver `tests/nightly/driver.h`; it runs in every release-candidate and gates
its tag.

**The harness builds.** `make build` builds, beside the programs that ship,
`build/harness/openchimed` and `build/harness/openchime-gui`: the same sources
with the release's flags and the harness compiled in (`OC_HARNESS`, the
`harness` flavour, `tools/make/libs.mk`). The harness is the client's driven
mode (`--harness`), the daemon's barrier and clock (`SYNC`, `CLOCK_ADVANCE`,
`OPENCHIME_DEV_TEST_HOOKS`), its held wall clock (`OPENCHIME_HARNESS_WALL_MS`)
and the stand-ins below. The test build (`OC_TEST_SEAMS`), which `tests/test/`
is built with, carries the same seams, so each has a unit test of its own.
None of it is in what ships: its names carry `_harness`
([STRUCTURE.md](../STRUCTURE.md) §4), the release's archives are checked to
define none (`tools/dist/no_test_seams.sh`, run by `make dist PART=packages`),
and the shipped programs refuse those options and settings.

**Linux, the desktop client and the server.** Behaviours only the Windows
client, the browser client or the terminal client has stay in [FEATURES.md](./FEATURES.md)
marked not yet tested, with that reason, but for what "The browser" below
covers. The daemon's own web pages (sign-in,
two-step, passkeys, password reset) are passed through as the person's
browser would, by the driver, and asserted there as the browser client's work.

**Nothing in it waits for a time.** No step sleeps, polls a time or has a timeout, and no
flow clicks by position: a control is clicked by its automation id. The daemon
is up when it says so (`READY=1` on `NOTIFY_SOCKET`); a client's step ends when
its command is answered; one that needs the daemon ends on its barrier
(`ui_sync`) or its clock (`ui_daemon_clock`); time passes only when a flow
moves the clocks. A check that something did not happen stands behind a later
answer that must follow it (§2.3).

**Nothing a frame shows is random.** A frame is compared exactly, so what it
shows is the same on every run and on every machine of the same image:

- **Ports.** Every program and stand-in of a flow listens on the next port from
  21000, from the first again at each flow (`oc_test_free_port`,
  `tests/nightly/testenv.h`), and a client's browser sign-in on one the driver
  names (`OPENCHIME_DEV_HARNESS_SIGNIN_PORT`). A port something else listens on
  fails the flow: another would only show a different number.
- **Random bytes.** The driver gives each daemon and client it starts a seed
  (`OPENCHIME_HARNESS_SEED`, `OPENCHIME_DEV_HARNESS_SEED`), and its own draws the
  flow's name. What a function draws then follows from the seed, the function's
  name and how many times it has asked (`ocs/random.h`), whatever other threads
  draw meanwhile: tokens, codes, keys and the daemon's certificate. Each start
  has a seed of its own, so a restarted daemon draws nothing it has stored.
- **The machine.** The daemon's memory for heavy work is set
  (`OPENCHIME_HEAVY_MEMORY_MB`), not a share of the machine's; a client's time
  zone is the flow's.
- **Bars.** A driven client draws an upload's bar at where the upload is, not
  easing towards it, and a microphone's level at half when anything is heard.
- **Pictures and sound.** A step of a client's clock ends once every thread that
  captures, encodes, sends, decodes or plays has done what fell due in it
  (`ocv_media_clock_settle_harness`), and `ui_advance` ends with what one client
  sent another taken in, so a frame shows the picture due at the time it reads.
  The media clock starts at a fixed time, and a picture is encoded on one thread,
  since both show in it.
- **Waits.** A step is the act, its barrier and one look (§2.3), never a loop of
  small clock steps until something shows. A clock goes to the moment a thing
  falls due, in one advance; `ui_clock_upto` brings it to a fixed moment before
  a frame.
- **Names.** Each frame has a name of its own; one used twice in a run fails.

Frames are captured and compared on the runner only: a baseline by
`test-baseline.yml`, the comparison in the release-candidate's `make test-rc`.
A pull request captures every flow's frames twice, on two runners, and the two
must be the same, byte for byte: what a frame shows that differs between runs is
found there, before it is merged. Those captures go nowhere.
`build/tests-nightly --baseline`, and so `make test-baseline`, stops before any
flow anywhere but on GitHub Actions, since another machine's frames are not the
runner's. When the comparison fails, the run keeps `build/ui-out/` as its
artifact: each frame as drawn, and under `changed/` the before and after of each
that differs, with their trees. A difference is worked from those, and a frame
that differs with no change meant to alter it is a fault to fix at its source.

**The browser.** The `web` suite and `files/pdf_web` run the web client itself:
what only the page's own code does, its storage and its audio, runs nowhere else.
`tests/nightly/browser.h` starts the machine's Chrome or Chromium headless,
speaks the DevTools protocol to it on a pair of pipes, and opens the client from
the harness daemon that serves it: the harness build of the web client
(`build/web-harness/`, `tools/make/web.mk`), the sources and flags of the one
that ships with the harness compiled in, never shipped. The flow signs in on the daemon's
own page, finds controls by their automation ids in the layer the client keeps
for assistive technology, and presses them with the browser's own mouse.

The client in the page is driven as the desktop one is (`harness.web.c`): the
driver puts an object in the page before any of its scripts, through which the
client takes the same commands, and it has no loop of its own. A page may not
block, so the client waits for a command, and `sync` for its answers, with its
stack put by, the browser's own turns between. `sync` ends when nothing is under
way: no answer owed, no connection being made, no transfer running, and nothing
more asked for by what came. A step is the act, a `sync` and one look. The
page's clock, its `Date` and the client's own, is held at the run's instant,
the daemon's with it. What is not the client has no `sync`, and is waited for by
the browser's own event: a page loaded, a file saved, a change to the document
of the site that embeds the chat, so much sound gone by. A page that crashes, a browser that is gone, and a client whose code
stopped or could not load each fail the step at once, saying so.

The `web/widget_*`
flows open a site of the driver's own instead, which embeds the chat ([WEB-WIDGET.md](./WEB-WIDGET.md) §8). Each command and each wait is written to the run's trace,
`build/ui-out/trace.log`, as a desktop client's are. What a page looks like is not compared with a baseline frame, since the
browser's version is the machine's; the flow asserts what was drawn and saved.

**The clocks are held, all of them.** The daemon holds both its clocks from its
start, the wall clock at the run's instant, so every time it stores and sends is
the same on every run. A client holds its wall clock from its start
(`OPENCHIME_DEV_HARNESS_WALL_MS`) and its monotonic and media clocks from its
first `clock` command. Two driver steps move them:

- `ui_daemon_clock(d, ms)` sends the daemon `CLOCK_ADVANCE`
  ([PROTOCOL.md](./PROTOCOL.md) §5.16s) on a connection of its own and returns
  on `CLOCK_ADVANCE_DONE`: both clocks moved, every sweep whose interval has
  passed run, every worker asleep until a time now passed woken and settled,
  and everything they started done and sent.
- `ui_advance(d, clients, n, ms, step)` (`flow_advance(f, ms, step)`) moves the daemon and every client of the
  flow together: `ui_daemon_clock`, then each client's `clock {advance_ms}`,
  which moves its clocks and the media clock (`ocv_media_clock_advance_us`),
  so the synthetic camera, screen and microphone, the recorder, the player and
  the call engine move only with it. A call, a recording or anything both
  sides time is driven this way, in steps (`step`) no longer than the shortest timer
  the flow is exercising: past a timer to see it fire, short of it to see that
  it does not.

**The pieces.**

- The **driver** starts `build/harness/openchimed` in a process of its own, as
  a deployment starts it: development mode, its own data directory, its users
  from `OPENCHIME_DEV_USERS`, its clocks held. It learns the daemon's
  certificate from a first connection and pins it for every one after
  (`ui_daemon_pin` again after the certificate changes). `ui_daemon_run` starts
  it as an operator does, with exactly the settings given, and
  `ui_daemon_exit_code` and `ui_daemon_logged` read what became of it; the
  server suite starts it so for each setting, command and option.
- The **client** is `build/harness/openchime-gui` with `--harness <port>
  --harness-token <t> --harness-headless`, in a home of its own (`HOME` and the
  XDG directories under a temporary folder), drawn by SDL's software renderer
  on its offscreen video driver: no display, so it runs on the nightly's
  runners. It connects to the driver and presents the token; a wrong one is
  refused and the client ends. It then takes one JSON command per line and
  answers each with one JSON line. Its transport is
  `libs/ocgui/src/ocg/harness.c`; the commands are `libs/ocgui/src/ocg/main.c`'s
  (`harness_step`), because it is the app's state they change. It touches
  nothing of a person's installation: no remembered workspace, no stored
  session, no tray, toast or link registration; the keyring, the
  notification service, the clipboard, the idle monitor and focus are the
  harness's own, read and set by `platform` and `platform_set`.
  The clients always run headless.
- **One command, one frame.** The loop is the client's own `pump()`: in
  harness mode each turn reads one command, applies it, takes in what the
  core has, ticks, draws exactly one frame, and answers with that frame's
  number.
- **The barrier.** `sync` sends `SYNC` ([PROTOCOL.md](./PROTOCOL.md) §5.16s) and answers once
  `SYNC_DONE` is folded into the model: everything the client sent before is
  done, the work off the daemon's writer it started included, and its results
  and fan-out taken in. What arrives can prompt the client to ask for more, so
  a round is taken in, ticked and drawn, and rounds repeat until one prompted
  no request.
- **The kits.** `flowkit.h` starts a flow's daemon and clients and ends them
  (`flow_start`, `flow_client`, `flow_end`); `roomkit.h` opens a room of
  alice, bob and carol, each with a protocol connection and, on asking, an app
  (`room_open`, `app_as`); `testsignin.h` signs a client in through the
  daemon's page as a browser would; `testpki.h` is a committed private PKI, so
  no test makes a key.
- **What the harness adds to the client's tree.** Some of what a person sees
  is drawn outside the main window: the recording and sharing bars, and
  OpenChime's own notification window. A harness build lists their buttons
  and lines in the app's tree (`recbar.*`, `sharebar.*`, and the notification
  window's stack in `platform`), so a flow reads and invokes them as a screen
  reader would; a window flashed for attention, and what the idle monitor was
  asked, are recorded there too. Nothing else differs from what ships.
- **Raw requests.** `ui_http` sends an HTTP request over the pinned TLS
  connection (a `Content-Length` or `Host` among its headers replaces the one
  it would write); `ui_raw` sends exact bytes, over TLS to the main port or
  plain to the health port, for what a well-formed client cannot send;
  `ui_browse` follows a page as a browser would.

**Settings are the run's.** `settings` takes `dpi` (96 is 100 %), `w` and `h`
(the window, in pixels), `tz`, `theme` (`dark`, `light`), `textsize` (0-3),
`density` (0 compact, 1 cozy), `motion` (`on`, `reduced`, `system`) and
`front`. They are kept over whatever a workspace's stored preferences say.
Nothing is read from the desktop, so a run is the same headless or visible.
Every flow runs at the defaults, `UI_DEFAULT` (96 DPI, 1120×820, UTC, dark,
text size 1, cozy); each setting's own behaviours are the shell suite's.

**The commands.**

| Command | Members | Does |
|---|---|---|
| `settings` | as above | sets them; answers once the window reports the new size and scale and every event the change caused is handled, with the pointer parked outside the window |
| `clock` | `set_ms`, or `advance_ms` once set | holds or steps the client's clocks and the media clock |
| `signin` | `ws`, `host`, `port`, `fp`, `source`, `verifier`, `token` | signs in with a browser sign-in's result; `fp` pins the daemon's certificate |
| `sync` | | the barrier, above |
| `settle` | | the same when connected, and answered at once when not: `ui_check` sends it to every client running, where there are several, so that what each was still sending the others is on the frame |
| `click` | `id`, or `x` and `y`; `fx`, `fy`; `button` (`left`, `right`), `clicks` | by automation id runs what the accessibility invoke runs (a left single click), else a click in the item (at `fx`, `fy` of its width and height, its centre by default); by position, in the frame's pixels |
| `move` | `x`, `y` | the pointer |
| `drag` | `x`, `y`, `x2`, `y2` | the left button pressed, carried and let go, as a hand drags |
| `drop` | `path` | a file dropped on the window from outside it, as the system delivers one |
| `key` | `key` (an SDL key name), `ctrl`, `shift`, `alt` | one press, its text with it when it types one |
| `text` | `s` | typed text |
| `compose` | `s`, `start` | an input method's text still being composed; an empty `s` ends it |
| `wheel` | `x`, `y`, `dy` | the wheel |
| `open_url` | `url` | a link handed over as another launch of the app hands it |
| `platform` | `clear` | what the app asked of the desktop since the last `clear`: notifications, the keyring, the desktop's other services |
| `platform_set` | `key`, `value` | the desktop's side: a notification acted on, the keyring's answers, focus, the clipboard |
| `frame` | | one frame, nothing else |
| `tree` | | the accessibility items of the last frame (kind, id, name, rect in pixels) and the keyboard's place (`focus`); no frame |
| `shot` | | the last frame's pixels: `{w, h, bytes}`, then that many bytes of RGBA; no frame |
| `quit` | | the client ends |

A control the flows click has an automation id in the existing scheme
(`composer.*`, `msg.react.%d`, `poll.%llu.%u`, `modal.button.%s`, `prefs.*`,
and the like); a control that had none was given one with the flow that needed
it.

**The stand-ins.** Everything outside the run is played on loopback by the
driver, in threads of its own, or is a fixed engine in the harness daemon;
nothing reaches a network beyond loopback, a real device, a display or the
desktop. The daemon finds each by name through `OPENCHIME_DEV_HARNESS_RESOLVE`,
the client through `OPENCHIME_DEV_HARNESS_CLIENT_RESOLVE`
([CONFIG.md](./CONFIG.md)).

| Stand-in | File | Plays |
|---|---|---|
| HTTP server | `stubhttp.h` | the small HTTP/1.1 server, plain or TLS, the others are built on |
| Central | `stubcentral.h` | the OpenChime services at `OPENCHIME_ENROLL_URL`: enrollment and a managed box's claim, the address report and its proof, the box's certificates, queued invitations, push and invitation mail (recorded), release notes, the sign-in relay; any path can be made to fail |
| A certificate authority | `stubacme.h` | an RFC 8555 ACME directory that validates by tls-alpn-01, dialling the daemon's listener as a CA does; can refuse, and offers renewal information |
| An object store | `stubs3.h` | an S3 endpoint, objects in memory, every request's AWS signature checked; can fail on asking |
| A sign-in provider | `stubidp.h` | an organization's OpenID provider over TLS for its name |
| The person's devices | `stubauth.h`, `wa_fixture.h` | a passkey authenticator and an authenticator app, for the daemon's sign-in pages |
| A summary model | `stubsummary.h` | an OpenAI-style chat-completions endpoint answering what the flow queued |
| The web | `stubweb.h` | the sites a link preview reads, an AI client's metadata, the summary model's files, the targets an outgoing webhook posts to |
| Speech | `OPENCHIME_DEV_HARNESS_SPEECH` | fixed read-aloud and recognition engines: a tone a segment, and the phrases `OPENCHIME_DEV_HARNESS_STT_SAY` names |
| Cameras, screens, microphones | `OPENCHIME_DEV_AUDIO`, `OPENCHIME_DEV_CAPTURE` | the synthetic devices, and their denied variants |
| The machine | `OPENCHIME_DEV_HARNESS_LOAD`, `OPENCHIME_DEV_HARNESS_KEYRING` | the load the summaries' gate reads, a quiet machine's when it names none; a machine with no keyring |

**The suites.** One per area of [FEATURES.md](./FEATURES.md), each a `tests/nightly/<suite>.c`
defining `run_<suite>_tests`, its flows run by `FLOW` (`check.h`); and
`conversation.c`, the first proof: alice and bob sign in through the daemon's
page and exchange messages. Each [FEATURES.md](./FEATURES.md) behaviour of an area names the
flow that asserts it (`` `<suite>/<flow>` ``), or says why it is not asserted
or not yet tested. Each flow's comment lists the behaviours it asserts, in
[FEATURES.md](./FEATURES.md)'s words. `build/tests-nightly <suite> …` runs some
suites, `OC_TEST_FLOW=<flow>` one flow; the runner prints each suite's flow count and
time, and the total.

| Area | Suite | Flows | Asserted | Not asserted | Not yet tested | Why not, mostly |
|---|---|---|---|---|---|---|
| Sign-in, accounts and sessions | `signin` | 22 | 266 | 33 | 117 | the browser and terminal clients' sign-in, not in the nightly yet; time a held clock does not measure |
| Workspaces and connecting | `workspaces` | 15 | 152 | 9 | 22 | the browser and terminal clients |
| Channels | `channels` | 36 | 153 | 2 | 4 | the terminal client |
| Direct and group messages, encrypted DMs | `direct` | 16 | 140 | 14 | 9 | the terminal client; limits a 4,000-character box or 17 people cannot reach |
| Messages: send, edit, delete, forward, move, delivery | `messages` | 24 | 183 | 17 | 26 | the terminal client |
| Composer and formatting | `composer` | 22 | 221 | 1 | 19 | the terminal and browser clients |
| Threads | `threads` | 8 | 60 | 1 | 5 | the terminal client |
| Reactions and emoji | `reactions` | 8 | 83 | 1 | 4 | the terminal client |
| Polls, to-do lists, snippets, tables | `structured` | 9 | 99 | 4 | 8 | the terminal client; the shared lexer, the unit suite's |
| Pins, saved, reminders, drafts, scheduled messages | `keep` | 8 | 116 | 1 | 5 | the terminal client |
| Unread and read state | `unread` | 12 | 49 | 1 | 5 | the terminal client |
| Search | `search` | 6 | 50 | 1 | 2 | the terminal client; the shared query parser, the unit suite's |
| Notifications, mute, block, do-not-disturb, email, push | `notifications` | 20 | 190 | 34 | 12 | the terminal client; Windows-only behaviours; the desktop's own notification service |
| Presence, status, typing | `presence` | 7 | 40 | 1 | 6 | the terminal client; the desktop's idle monitor |
| People, profiles, groups | `people` | 9 | 87 | 1 | 4 | the terminal client |
| Files, images, previews | `files` | 14 | 137 | 10 | 5 | the terminal client; a decode or a store failure no test file causes |
| Calls: audio, video, screen sharing, recording | `calls` | 31 | 247 | 95 | 10 | inside the recorder, the relay's UDP path, the call keys and the media engine, which a flow sees only as a call that works; the unit suites |
| Video messages | `video_messages` | 8 | 70 | 39 | 5 | inside the export worker, the encoder and the player, which a flow sees as a valid video that plays; the unit suites |
| Read-aloud | `read_aloud` | 7 | 66 | 44 | 1 | the built-in voice's pronunciation and data, replaced by the fixed engine; the unit suites |
| Voice input | `voice_input` | 6 | 50 | 39 | 0 | the built-in recognizer and the segmenter, replaced by the fixed engine; the unit suites |
| Summaries | `summaries` | 9 | 69 | 114 | 18 | the summary worker, its load gate and the engines, inside the daemon; the unit suites; the terminal client |
| Client shell: navigation, sidebar, palette, keyboard, preferences, appearance, accessibility, window and platform | `shell` | 11 | 163 | 193 | 58 | the terminal and browser clients; the accessibility bus and the desktop's services a headless run lacks |
| Administration and moderation | `admin` | 7 | 106 | 53 | 10 | the terminal client; a provider sign-in workspace; the invitation mail's unit suite |
| Integrations: Pulse API, MCP, agents, webhooks, link previews | `integrations` | 15 | 253 | 7 | 15 | the terminal and browser clients |
| Integrations: Block Kit's newer blocks, through apps in JavaScript and WebAssembly and over the Pulse API | `apps` | 8 | 25 | 0 | 0 | — |
| Compliance and data: retention, audit log, export, import, legal hold | `compliance` | 4 | 11 | 1 | 0 | a call's removal with its recording, in part |
| Running the server: settings, command line, storage, TLS, relay, central services, limits, logs, upgrades | `server` | 30 | 191 | 120 | 4 | disk pressure no setting can fake; the image's replication, checked by make dist; limits beyond a flow; the unit suites |

Packaging, installing and releasing, and building, testing and contributing,
have no suite: no client flow reaches them, and `make dist` and the release's
checks cover them.

**A screenshot per flow.** Every flow that drives a client ends on
`ui_check_end(c, suite, "<flow>_end", &UI_DEFAULT)`, which settles the client
first, so that what someone else did last is in the frame; a flow with no client
(a server flow that checks an exit code or a log) ends on its assertions. A flow may
compare key frames before its end too.

**The baseline.** `ui_check(client, test, step, settings)` compares the tree and
the frame with `build/nightly-store/baseline/<test>/<step>_<settings>.tree.json`
and `.png`, exactly; a baseline frame belongs to its settings. Nothing of a
baseline is in the repository, and nothing that captures or uses one commits
anything: `tools/policy/structure.sh` refuses a frame, a tree or a manifest
under `tests/nightly/data/`. A capture is kept in the bucket on the
`oc-baseline` rclone remote: its frames under `baseline/<hash>/`, by the
SHA-256 of their manifest, and the manifest, each frame's SHA-256 and name,
under `baseline/commits/<commit>.manifest`, uploaded after the frames so a
capture cut short is never used. A commit uses the capture of the newest
captured commit that is it or one of its ancestors
(`tools/nightly/baseline.sh pick`): a commit that changes no frame needs no
capture of its own, and a capture from another line of history is never used.
`make test-rc` fetches it before the run (`tools/nightly/baseline.sh fetch`):
the manifest to `build/nightly-store/baseline.manifest`, the frames to
`build/nightly-store/baseline/`, and fails, naming what to capture, when there
is none. Before any program starts, the suite checks the baseline against it;
missing, extra or different, and it refuses to run, saying a new baseline must be
captured -- a failure, never a skip. A difference from a baseline frame fails naming
the file, and what was seen is left under `build/ui-out/`.

**Capturing the baseline: the baseline report.** It is done on purpose, never by a
normal run, and only on the runner `make test-rc` compares on: `test-baseline.yml`,
started by hand on `staging` for its tip, named as the `commit` input
(`gh workflow run test-baseline.yml --ref staging -f commit=<tip>`), when
`staging` holds a change that means the frames to change (a change to what a
flow shows) or a new runner image draws differently, before the release is
graded; never on a schedule, a feature branch, `main` or a person's machine,
whose frames would not be the runner's. The run stops when the commit it
checked out is not the one named, so the frames are always that commit's. It
builds the commit, captures each group of flows (`make test-baseline
PART=flows-<n>`) and puts them together (`PART=merge`), and keeps the frames, the manifest
and the report as the run's artifact, `baseline-<short commit>`, where the
frames are reviewed; it commits nothing and opens no pull request. A frame that differs in `make test-rc` with no such change is a
regression, not a reason to capture. `make test-baseline` first fetches the capture the commit would use now, when
there is one, then runs `build/tests-nightly --baseline`, which writes
every screenshot to `build/nightly-store/baseline/`, writes and prints their
manifest, `build/nightly-store/baseline.manifest`, and then reports only what a person needs to look at: the
screenshots that are new (`ui: new screenshots:`) and those that differ from
the ones saved before the run (`ui: changed screenshots:`), each by name, with
a before and an after of each changed one, tree and frame, left under
`build/ui-out/changed/`. A run that changed nothing says `none` twice.
`make test-baseline` then uploads the frames and the manifest as the commit's
capture (`tools/nightly/baseline.sh upload`). A person looks over the artifact
before the release is graded; the grading names the capture the
release-candidate will use, and approving the graded commit approves it.
Baseline frames are Linux's: the Windows client is not driven.

**Running it.**

    make test-rc                                                  # the whole release-candidate suite, the proof among it
    gh workflow run test-baseline.yml --ref staging -f commit=<tip>   # capture a new baseline, on the runner
    tools/nightly/baseline.sh fetch build/nightly-store <commit>   # the capture a commit uses, from the bucket
    OC_TEST_FLOW=listeners build/tests-nightly server             # one flow
    build/tests-nightly conversation; cat build/ui-out/trace.log  # each command and its answer

### 2.3 Determinism rules

Unit tests must be reproducible and independent of wall-clock or environment:

- Any use of `rand()` seeds it explicitly (e.g. `srand(12345)`).
- No test asserts an exact wall-clock timestamp. Tests assert *relative* facts —
  ids strictly increase, a timestamp falls inside a window the test itself
  bounded — never a literal `now()`.
- **The code reads the time only through `libs/ocsys/src/ocs/clock.h`**: the monotonic
  clock (`ocs_clock_mono_ms`) for ages, timers and deadlines it checks itself,
  the wall clock (`ocs_clock_wall_ms`, `ocs_clock_wall_s`) for timestamps.
  A test takes it with `ocs_clock_hold(mono_ms, wall_ms)` at a fixed instant
  it names -- in the test suite `ocs_clock_hold(OC_TEST_MONO_MS,
  OC_TEST_WALL_MS)` (`tests/test/check.h`), never the real readings, so nothing
  depends on the date it runs on -- and then it moves only by `ocs_clock_advance(ms)` (both clocks) or
  `ocs_clock_set_wall(ms)`, until `ocs_clock_release()`; reads and moves are
  atomic, so the code's threads may read while the test moves it.
  `test_call_rejoin_grace` in `tests/test/netloop.c` passes a call's grace this
  way, by advancing past it. Not held, by design: how long work really took
  (`ocs_clock_real_ns`, a render's real-time factor), which no test asserts, and
  the deadline handed to the kernel for a timed wait (`ocs_clock_deadline`);
  `clock.h` lists the rest. A worker that sleeps until a time waits in
  `ocs_clock_wait_until` (or `ocs_clock_sleep_ms`) instead: with the clock
  held it ends only when the held clock reaches the time or it is signalled,
  and `ocs_clock_advance` wakes it at once. With settling on
  (`ocs_clock_settle_harness`, the harness and test builds), an advance returns
  only once every thread it woke is waiting again, so what came due has been
  done; a thread whose step needs the very loop that is advancing the clock
  (the certificate worker, whose CA dials back into the daemon's listener) is
  exempt (`ocs_clock_settle_exempt_harness`) and counts its own work instead.
  `tests/test/clock.c` checks the held clock; no suite compares it with real time.
- **An app's processor time is the test's too.** A run is stopped by the
  processor time it uses, which differs on every machine, so in the test and
  harness builds a run is taken to use what the test says, all of it at its
  start (`ocd_apprt_cpu_harness(ms)`, over `wk_cpu_harness` and
  `pyk_cpu_harness`; nothing unless a test says so): a run allowed no more than
  that is stopped, every other runs to its end. The fuzzing builds keep the real
  limit. The unit suites wait for apps on one barrier,
  `ocd_netloop_seam_apprt_settle`: back once every app event handed over has
  been run and everything it said has been taken in.
- **Where time passing is the behaviour under test, the test moves the clock
  the code reads** rather than sitting the time out: the one clock above, which the event loop's seam and its sweeps
  (`ocd_netloop_seam_tick`) read too (a session's last-seen interval, a device
  code's life) and the writer reads (a token ageing, a restore window closing:
  there is no other clock for time); the time a stepped
  worker's step is given (`<worker>_step(w, now)`, which says when it is next
  due: the certificate worker's ARI window among them); and the media clock
  (`ocv_media_clock_hold` and `ocv_media_clock_advance_us`, `libs/ocav/src/ocv/media.h`), which
  the synthetic camera, screen and microphone, the recorder and the player all
  read and wait on: held, it moves only when the test moves it, so a recording
  holds every frame the camera made however slow the host, and a test moves it
  a frame or a step at a time and steps the recorder or the player on its own
  thread. The call engine paces its sending, playing and viewing on it too. Each puts
  the clock back when nothing reads it any more. Also injectable is the interval a periodic job
  runs at (`ocd_dbwriter_set_idem_retention`, `ocd_netloop_set_relay_silence_ms`,
  `ocd_netloop_set_presence_rate_ms`, `OPENCHIME_DEV_CALL_TIMERS`,
  `OPENCHIME_DEV_VIDEO_CAP_MS`).
- **A check that something does NOT happen never waits out a timeout to say
  so.** In the test suite nothing waits at all: the test runs the steps that
  could have produced the thing (the seam fed, the writer run until nothing is
  queued, the relay pumped on the test's own thread) and then looks, behind
  something that must come *after* the thing it rules out where there is one:
  the daemon answers a connection's requests in order, so a channel-list
  request is a fence behind which everything already queued for that
  connection has been written (`count_frames` in `tests/test/netloop.c`); the
  relay handles one socket's datagrams in order, so a revoked token sent before
  a valid one would reach the listener first; a queue plays in order, so what
  is offered next shows what was queued before it. The nightly suite never
  waits either: its check that something did not happen stands behind a later
  answer that must follow it (`sync`, `ui_daemon_clock`'s `CLOCK_ADVANCE_DONE`,
  a client's next frame), and no step sleeps or has a timeout. A negative check
  that sits out a read timeout proves nothing: the thing may come a moment later.
- **A recording is as long as its checks need, not longer:** the shared one
  crosses the 2 s keyframe the poster and the slow-decoder check need; the
  screen recording is a second and a half, enough for the narrator's pause and
  a second of talking.
- **Every `test_dbwriter` database starts as a copy of one migrated template**
  (`start_db` in `tests/test/dbwriter.c`) rather than migrating from nothing; the
  other suites start their writers on fresh paths, which migrate on boot.
- **No rate is measured.** How many frames a second of real time yields is a
  property of the machine. A test of a recording's frame count, its length, its
  frames' spacing or how its tracks end holds the media clock and asserts the
  exact number (`CHECK_IS`, which prints the number it got).
- Unit tests reach no network: what they open is a socket pair, or a socket
  bound to loopback (the relay's UDP socket, a loopback listener).
  **Several suites use real files on disk**, not
  `:memory:` — `test_dbwriter`, `test_push` and `netloop` each open a
  database, and `client_core` its credential stores, because they exercise
  migration-on-boot, WAL behaviour and multi-connection paths that an in-memory
  database does not reproduce. Each suite's files live in **a directory of its
  own**, made under `$TMPDIR` (else `/dev/shm`, else `/tmp`) by `oc_test_mkdtemp` (`tests/test/testenv.h`) and
  removed at its end — never a fixed name under `build/` or `/tmp/`, which two
  runs of the same checkout, or two checkouts, would share. The
  purely-logical suites (codec, framebuf, mention, richtext, searchq) touch
  nothing.

### 2.3a Brittle tests

**A flaky test is a bug.** A test that gives a different result on the same
code -- fails once and passes the next time, with nothing changed -- gets an
issue when it is first seen, and is fixed or removed before the next merge to
`staging`. A failed run, local or in CI, is never re-run to get a pass: a pass
on a re-run counts for nothing, and the failure is the one to explain.

**A test is brittle if its result can change without a change in behaviour a
person, an operator or an integrator could see — or if it can stay green while
that behaviour regresses.** Both are defects in the test: the first fails a
run in which nothing broke and teaches everyone to re-run; the second passes
one in which something did. Every rule below follows from that one.

**What is compared exactly, and what is not.** Exact matching is kept for
machine contracts only: wire and protocol bytes and opcodes, error codes and
HTTP statuses, configuration names (`OPENCHIME_*`), the version line, JSON
field names, and the hashes of committed data. **No C test matches a person's
words** — a page's sentence, an error's text, an e-mail's or an invitation's
wording, a prompt — not even where the words are part of a contract: text that
is registered or legal is checked through the constant that holds it, or its
hash, in one place. Everything else is asserted as an outcome (the account
exists, the token works, the message arrived), as parsed structure (JSON
through jsmn, a page through its markers), or as a stable identifier. Where a
test needs to know a state the code only said in words, the code gains a
**stable machine marker** and the test reads that:

- The daemon's pages (`libs/openchimed/src/ocd/webpages.h`) name their screen on
  `<main data-oc-page="…">` (`signin`, `security-on`, `device-confirm`, …),
  report an outcome as `data-oc-result="…"` (`password-changed`,
  `password-set`, `approved`, `denied`, `step-on`, `step-off`,
  `passkey-added`) and a refusal's kind as `data-oc-error="…"` on its message
  (`pw-mismatch`, `pw-short`, `bad-credentials`, `code-wrong`, `rate-limited`,
  … — `ocd_page_err`, one code per kind, its sentence beside it in one table).
  The static pages carry `data-oc-page="invalid"` and `"unavailable"` on
  `<body>`. `tests/test/testsignin.h` reads them: `oc_test_page_is`,
  `oc_test_page_result`, `oc_test_page_error`, `oc_test_page_any_error`.
- The password policy (`libs/openchimed/src/ocd/pwpolicy.h`) returns a verdict
  (`OCD_PW_TOO_SHORT`, `OCD_PW_COMMON`, …), not a sentence;
  `ocd_pw_verdict_text` words it.
- The client's loopback page (`libs/ocapp/src/oca/signin.h`) carries
  `data-oc-result="signed-in"`, `"refused"` or `"pending"`.
- The image's entrypoint says what its boot did as `entrypoint: <key>=<value>`
  lines (§3.2), and the workflows read those.

A literal that is the test's own data — given to the code and looked for again
— is an identity, not the code's words, and is compared exactly. A machine
contract whose shape is not obvious says so, on the line or the line before:
`/* contract: <why> */` (an HTTP header, a signature, a decoded claim).

**One wait, one look.** The rule for every test of every suite: act, wait for the
event itself, look once. The wait has no limit of any kind: no timeout, no count
of tries, no cap on a loop. A broken test waits forever, and the last line of its
log is where it waits; a limit would turn a missing event into a guess about how
long is long enough, and a guess fails on a slower day. What is looked for is the
exact thing: a value, never a range it may fall in.

- **The test suite does not wait at all.** A test in `tests/test/` drives the
  code's steps itself, on its own thread, with the clock held, and checks what
  came out ([WRITING-TESTS.md](WRITING-TESTS.md)). A reader of frames reads until
  the frame it wants, or until the seam says nothing more will come.
- **The nightly suite waits on what the programs say:** the daemon's readiness
  word, a command's answer, the client's barrier (`ui_sync`), the daemon's
  (`ui_daemon_clock`), a process's exit, a closed connection. When one barrier
  comes back before some work is done, that work is counted in the barrier
  (`OCD_HARNESS_WORK_BEGIN`, the client's `hs_sync`); the test never repeats it.
- **Time** is a held clock, moved once to the moment a thing falls due (§2.3). A
  database another connection has locked is waited for without a limit
  (`oc_test_db_waits`).
- A loop may repeat an input (sixty renames, ten key presses) or walk a list; it
  may not repeat a look.

`tools/policy/structure.sh` fails a change to either suite, a library's suites or
a helper header that calls a sleep, sets a socket's or a database's time limit,
waits on a descriptor with a time, reads a real clock, or repeats a step up to a
count until something is so. The test suite may not start a thread or a process
either. Neither runner has a guard against a hang, and no workflow sets one.
- A fake that models a slow peer on purpose says so:
  `/* slow-on-purpose: <why> */`.

**Negatives.** Every check that something did not happen is paired with a
positive control that shows the check could have seen it: a fence that must
come after the thing ruled out (§2.3), or the positive half asserted first
(the three jobs were taken in and are counted as waiting; then none came
back). An absence on its own passes as readily when the code is broken.

**Speed and time.** No verdict depends on how fast code runs or on real time
passing: a loaded machine, or the sanitizer, changes nothing a test asserts.
A limit on speed is asserted as the mechanism behind it (the work was
batched, the cache was hit, no blob operation ran on the loop's thread, a
message was delivered while a backend read was held); a window, a moment or a
rate is asserted on a clock the test injects and moves (§2.3), or by an
explicit sweep through it, a step at a time, each waited on.

**Isolation.** Each test has its own data, paths and ports (§2.3, §2.4):
`tests/test/testenv.h`'s `oc_test_mkdtemp` and `oc_test_rmtree` for files,
`oc_test_free_port` or a port-0 bind for sockets, `oc_test_tree_path` for the
tree's own files, found from the test binary rather than the working
directory. A test that changes a process-wide knob (a call grace, a dev limit)
restores it, and a test that fails does not stop the ones after it from running
unless what failed was their setup.

**Skips.** A check that cannot run here — a tool not installed —
calls `SKIP("why")` (each folder's `check.h`): it prints a `SKIP` line and is
counted, and the runner prints the total at the end. **A skip is a failure,
everywhere**: the runner is meant to have everything, and a check that silently
stops running is a check that passes while what it covered regresses.

**Enforced.** `tools/policy/structure.sh` fails a change whose test-suite file
(`tests/test/`, `libs/*/tests/test/`) calls `sleep`, `usleep`, `nanosleep`,
`pthread_create`, `ocs_thread_create`, `fork`, `system` or `popen`, or whose
`test_` function is not `static void test_<what>(void)`
([WRITING-TESTS.md](WRITING-TESTS.md) §6). The rest of this section is held by
review, nothing checks it: a comparison (`strstr`, `strcmp`, `memcmp`, …)
whose literal argument has a space and lowercase words, unless it is the
test's own data or marked `/* contract: … */`; a `"/tmp/` literal in
`tests/`; and, in the workflows, `| grep -q` in a step under `pipefail` —
`grep -q` exits at its first match, the writer dies on the closed pipe, and
pipefail turns the match into a failure, so the output is captured first
(`grep -q … <<<"$out"`, or a file).

### 2.4 Which suites run where

A suite runs where its folder says (§1): `tests/test/` and the libraries'
`tests/test/` in `make test`, `tests/nightly/` in `make test-rc`. Each binary runs its suites one after
another, in one process, and ends by printing each suite's time, slowest
first.

In one process, a suite puts back whatever it changes there -- the
environment, a test knob, a signal handler -- because the next suite inherits
it: a suite that clears the settings it loaded, the mode the run was given
among them, fails a check in a later suite that has nothing to do with it.
And suites must not share anything outside the process: each
suite's files are in its own `oc_test_mkdtemp` directory, and a suite that
binds a socket takes its port from the kernel — it binds port 0 and reads the
port back (`getsockname`: the relay's UDP socket in `netloop` and `test_audio`,
a loopback listener in `test_sock` and `test_signin`), or, where the listener
is not its own to bind (the nightly suite's daemon process), takes one from `oc_test_free_port` and retries on
`EADDRINUSE` —
never a number derived from a process id or a fixed range, which another
suite or another run can be holding.

Password hashing in the tests is at test strength: every test writer is given
at most 2 MiB of Argon2id memory (`ocd_dbwriter_seam_set_pw_mem`; `dbwriter` and
`netloop` give theirs a few KiB), including the check an
unknown name gets and a new password's key, where production uses 19 MiB.
Passwords a test sets on the pages must pass the policy ([AUTH.md](./AUTH.md) §2): fifteen
characters or more, not common, not built on the username.

`make test-nightly` also runs every suite of the test suite under
ThreadSanitizer (address randomization off, `tools/nightly/tsan.supp` for the
one test-only reconfiguration), and under AddressSanitizer and
UndefinedBehaviorSanitizer, each in one process, one suite after another
(`tools/nightly/sanitizer.sh`, §2.2b). Under a sanitizer a test runs as it does
plainly: its steps on its own thread, the held clock (§2.3) moved rather than
waited on. The sanitizer run judges races in the code a test drives, and no
verdict anywhere depends on speed (§2.3a, "Speed and time"), so the
sanitizer's slowing, five to fifteen times and uneven, changes none. A timeout
that must fire fires when the test moves the held clock past it, and stays a
`CHECK`. And a test must not read an order the code does not promise -- a
count, a status or a flag taken to mean something happened before or after
another thread's step -- since the sanitizer's slowing is exactly what brings
the other order out.

---

## 3. Black-box integration

### 3.1 A C test client that reuses `protocol.c`

Integration tests drive the daemon with a small in-repo **C test client that
links the same `libs/ocwire/src/ocw/protocol.c` the daemon uses** — not a re-implementation of
the wire format in another language. This is a deliberate choice: a second
protocol implementation (e.g. a Python harness) would be free to silently drift
from the C encoder, so a bug that affects both in the same way would pass. One
source of truth for the frames means the integration tests also dogfood the
codec the real client will ship.

The test client is the event loop's seam (`netloop`) and the stepped client
(`client_core`), which speak every frame through the shared codec. The
nightly suite drives the real client program instead (§2.2c).

**Client-side TLS.** The wire protocol runs over TLS, verified as ARCH-10 says
(REQ-180); there is no plaintext fallback. The TLS library is mbedTLS (ARCH-51,
[TLS.md](./TLS.md)), used by both the daemon and the test client;
`tests/test/tls.c` exercises the handshake and the fingerprint check, both
ends on one thread over a socket pair with the committed keys (`testpki.h`),
and `client_core` the client's judgement of a certificate off loopback (an
address given to the stepped client, the peer's certificate handed to it by
the test, no network) — a root's word, the person's trust, a change, a
certificate for the workspace's name reached by its address, a published
fingerprint — and a connected client across its daemon's certificate
re-issued with a new key under the same name: back in on the new key with
nobody asked, whatever it had pinned before. With no TLS under the stepped
client, that the reconnection is a full handshake and resumes no session is
not checked.

**Local sign-in in the browser** ([AUTH.md](./AUTH.md) §8.10) is proven at every layer.
The nightly suite signs in through it: `tests/nightly/testsignin.h` plays the
browser -- the form POSTed to the daemon's page over TLS, the token read off
the 303 -- and the client presents that token, so their sign-in is a person's;
the same helper is in `tools/manual/`. In the test suite a sign-in is that
token minted from the writer (`oc_test_mint_signin`, `tests/test/testsignin.h`),
or the page itself as raw HTTP through the event loop's seam where the
password is what is tested.
`test_jwt`: a token the daemon's issuer mints verifies against its key, name and
audience, and not with a byte changed, for another audience, from another key or
past its time; a `sub` names a user only as `local|<id>`. `netloop`
(`test_web_signin`, a daemon of its own): the pages and their headers, escaping,
the setup token signing up the owner, a sign-in's token presented on `AUTH`
once and only with its verifier, a forged token, `Origin` and a non-loopback
redirect refused, a password change, a removed member, `AUTH{local}` and the
retired opcodes refused, and the account limiter in front of the page. `test_signin`: the tunnel against a
stub daemon on the committed self-signed certificate, stepped on the test's
thread, the listener's requests handed to its handler directly and its waits
passed on the held clock — the pages only, its own `Host` only, `Host`,
`Origin` and a `Location` rewritten to the daemon's origin, a certificate
other than the accepted one refused, and an answer slower than the budget for
reaching the daemon waited for — but not past the answer's own budget.
`client_core` (`test_browser_signin`): the stepped client's side, the test
answering as the daemon and handing the browser's request to the listener —
the probe, the URL handed to the frontend, the token presented with its
verifier, the tab answered only after the daemon has, the credential entry
filed under the workspace as named, Remember me off keeping nothing, a
refusal in the same words to the client and the tab, and giving up. No suite
runs the whole client against a daemon through the tunnel or directly at a
daemon a test root vouches for: sign-up with the setup token, the password
page reached by the client and a wrong password leaving it waiting are the
pages' tests in `netloop` alone. Mutation proofs cover the verifier, `Origin`, the tunnel's certificate and `Host` checks, the page's limiter and the subject.

**A device code** ([AUTH.md](./AUTH.md) §8.11): `test_protocol`
round-trips its four frames. `test_devicecodes` drives the table alone — pending,
slow down, collected once, denied once, gone, a code typed in lower case or
without its dash, the per-source cap, and expiry. `netloop`
(`test_device_signin`, a daemon of its own): the code's shape, `PENDING` and
`SLOW_DOWN` with the interval growing, the `/device` page naming the requester's
address, a wrong password and then approval, the token collected once and good
only with the verifier, a refusal, the user code refused as a device code, the
cap, the lookup limiter (429) and — on a second loop with a short life — expiry.
`client_core` (`test_device_client`): the stepped client, the test answering
as the daemon, on the held clock, at a self-signed daemon (the fingerprint
shown) and at a daemon a trusted root vouches for (none, and its own name), approval signing it in, cancel and expiry, and an approval slower than a
connection is given to sign in (a short `unauthed_ms`) signing in on the
connection that polled, with nothing said meanwhile. `test_tkqr`: the QR code's size,
quiet zone and finder pattern as half blocks. Mutation proofs cover the slow
down, expiry, the refusal, the lookup limiter, the per-source cap, polling by the
user code, single collection and the challenge binding.

### 3.2 Runner: a natively-run daemon

The nightly suite runs **the harness build of the daemon**,
`build/harness/openchimed`, as a deployment starts it -- from its environment,
as its own process, with its own data directory -- waits for its readiness
word, drives it through two clients, and stops it (§2.2c). The speech
round trip on the release binary is `make dist`'s (`tools/dist/speech.sh`).

**The container image is exercised by `make dist PART=image`, not
here.** The release-candidate builds it with buildah and, before pushing it,
starts the amd64 image with podman twice over (`tools/dist/image.sh` and
`db_restore.sh`):

- **Plain:** no bucket and no key, so no replicator; `/healthz` answers, and the
  image's own health check says so. The volume is one the daemon wrote as root, as
  earlier images did, and a sign-in secret is mounted root-only: no process is
  root, the whole volume is the account's and keeps its certificate, and the
  secret is as it was. Once more on a new volume, on port 443 and with no health port.
- **Replicated (ARCH-3, ARCH-39):** a bucket served as S3 on the runner by a pinned
  `rclone serve s3`, a process rather than a container (ARCH-38). A box given
  the deployment's six required `replica-*` files under `/etc/openchime`
  ([CONFIG.md](./CONFIG.md)) starts on an empty bucket, and its database and its identity
  reach the bucket under `<prefix>/db/` and `<identity prefix>/db/`, and
  nothing outside them, and nothing it wrote is root's; after it is stopped, a box given the same files on an
  empty volume restores both before the daemon starts and presents the first
  box's certificate — the identity (ARCH-66b) came back; a box given a data
  prefix never used beside the same identity prefix begins its data again and
  presents that certificate on an empty database; a restore asked for to a time
  before any copy stops the boot rather than starting empty; a box given the
  files with a wrong secret exits non-zero at the restore without creating a
  database; a box given the files without `replica-identity-prefix`, or
  without `replica-endpoint`, stops as misconfigured; and a box whose database
  a newer daemon wrote stops with status 4 before Litestream starts. What the boot did is read from
  `entrypoint.sh`'s stable tokens, one per line (`entrypoint: replica=on`,
  `replica=misconfigured`, `restore=`/`identity-restore=` `empty`, `ok` or
  `failed`, `data=too-new`), with exit status 1, 3 and 4 for the refusals,
  never from its sentences; the outcomes are checked as well — replica files in
  the bucket, `cert.pem` byte-identical, no database after a refused boot.

What it cannot show: the arm64 image is build-only, and no real S3 provider is
reached (the S3 backend's real-provider round-trip is ARCH-70's). The daemon's own
behaviour is covered by the assertions below and by the in-process suites.

### 3.3 Scenarios

The black-box run is `make test-rc`'s; every in-process scenario
below runs in `make test`. **Which level runs it is
the part that matters**, because the two levels reach different things: the
black-box run drives the daemon and the client as programs, each a process of
its own, and the in-process suites reach states a black-box run cannot drive.

Note the scope of the claim: the black-box run proves that the harness builds
work, which differ from the release's only by the harness. The shipped *image*
is `make dist PART=image`'s to prove (§3.2).

**Black-box, the harness daemon and two harness clients (the nightly
`conversation` suite):** both sign in on the daemon's page as a person does,
alice writes and bob sees it, bob answers and alice sees that, and four key
frames match their baseline frames (REQ-023, REQ-090/092; §2.2c).

**In-process, through the event loop's test seam over an inline writer, TLS
over a socket pair, the stepped client and the writer's own suite (`netloop`,
`tls`, `client_core`, `test_dbwriter`):**

- **Handshake/versioning:** a client advertising an unsupported range gets a
  `REJECT` with the right `VERSION_TOO_OLD`/`VERSION_TOO_NEW` code and a closed
  connection (REQ-110/111).
- **Auth ([AUTH.md](./AUTH.md)):** *local accounts* — signed in on the daemon's page,
  whose token reaches `AUTH_OK`; a wrong password is refused on the page and
  counted by the account limiter; a password sent in an `AUTH` frame is refused
  with `AUTH_SOURCE_UNAVAILABLE` and the connection closed; *OIDC mode* — an ES256 JWT signed by a **test issuer** keypair
  (standing in for the central service) reaches `AUTH_OK`, and a bad-signature /
  wrong-algorithm / wrong-audience / expired token is rejected; *session* — a
  reconnect with a stored session token resumes without re-auth, and a revoked
  session is refused; with three live connections of one user (a fresh
  sign-in marking its own session), a password change on the page closes every
  one, signing out this device leaves the others open, and signing out
  everywhere closes them all (REQ-023, REQ-100, REQ-182). The OIDC-mode tokens
  are checked by the writer (`test_dbwriter`) and `test_jwt`, not through the
  loop.
- **Messaging:** two clients in a channel — a `SEND` from one produces a
  `SEND_ACK` to the sender and a `BROADCAST` to both; ordering within the
  channel matches send order (REQ-092).
- **The first owner (`test_dbwriter`, `test_setup_invite`):** the setup token
  makes the owner once; only the newest one works, and none once an owner can
  sign in; a removed owner neither satisfies the last-owner guard nor stops a
  new token when every owner is removed (REQ-024, REQ-030).
- **Someone joins (`netloop` `test_admin_vertical`):** with the owner
  connected, an invitation redeemed on a second connection reaches the owner as
  an unasked `USER_LIST` of exactly the new member, before anything else.
- **What the browser is told (`test_signin`, `client_core`
  `test_browser_signin`):** the listener holds the callback until it is
  answered, and answers once; the tab says "You are signed in" only after the
  daemon has accepted the token, and for a person the join rules refuse, "You
  are not signed in" with the client's words for why.
- **Removing a member (`test_dbwriter`, `test_remove_user_integrations`):** the
  member's webhook posts nothing, even turned back on, and their push device
  tokens are gone (REQ-033, REQ-170).
- **Push device tokens (`test_protocol`, `test_push`, `netloop`):** a token
  too long, with a quote or a NUL is refused on the wire and by the writer, and a
  stored string that is no token is left out of the push body rather than written
  into its JSON (ARCH-85).
- **Before a sign-in (`test_dbwriter`, `netloop` `test_unauthed_closed`):**
  a name with no account is held on the auth pool like a wrong password; a
  refused `AUTH` closes its connection; a connection that never says `HELLO`, or
  never signs in, is closed once its time is up, and a signed-in one is kept
  (REQ-191).
- **Where signed requests go (`test_url`, `test_push`, `test_enroll`):** plain
  `http` to anything but loopback stops the boot for `OPENCHIME_ENROLL_URL` and
  `OPENCHIME_PUSH_URL`, and is refused by the push emitter and the enrollment
  client before any connection is made — 127.0.0.2, which reaches the host but
  is no loopback name, included (ARCH-84, ARCH-85).
- **Refusals in the client's words (`test_protocol` `test_error_texts`,
  `client_core` `test_roles_frames`):** every `OCW_ERR_*` code the suite lists
  (`REASON_CODES` in `tests/test/protocol.c`, kept beside the header by hand)
  has words, so a new code is checked only once it is added to that list; a
  refused role change reaches `last_error` as its code's words, not the
  server's text.
- **Idempotency:** the client sends again, after a dropped connection, with
  the same idempotency token (`client_core` `test_offline_outbox_frames`), and
  the writer answers a repeated token with the original `message_id` and no
  second row or broadcast (`test_dbwriter`) (REQ-093). The two are not run
  together over one connection.
- **A password change on the page (`test_dbwriter` `test_change_password`):** a
  wrong current password is audited as a failed sign-in and counts with the
  sign-in limiter, which then stops both the change and a sign-in (REQ-191).
- **Owner by identity (`test_joinrules`, `test_dbwriter` `test_oidc_join_rules`):**
  `subject:` admits that exact `<issuer>|<subject>` as owner with no verified
  address, and no other subject, issuer or letter case.
- **Never downward (`test_dbwriter` `test_oidc_no_downgrade`):** an emailed
  code for a Google user's address is refused with `AUTH_USE_PROVIDER` and makes
  no identity; Microsoft for a person known by emailed code links; with
  the writer's email-link switch on (which the daemon never sets) the emailed code links too.
- **The relay's published keys (`test_relaykeys`; `test_dbwriter`
  `test_relay_published_keys`):** a JWKS yields its P-256 signing keys as PEM and
  passes over another curve or type, a key for encryption or another algorithm,
  and a point off the curve; at most eight are taken and none is cut short. A
  published key is trusted beside the pinned one, the next set retires it, and the
  pinned key survives every set. The worker asks again when the relay is down and
  hands the writer what it answers.
- **Direct connections (`test_idtoken`; `test_dbwriter`
  `test_direct_identities`; `netloop` `test_direct_signin`):** ID tokens
  signed in the test with RSA, RSA-PSS and P-256 keys pass, and each of a wrong
  issuer, audience, `azp`, nonce or key, an expired or future token, `alg=none`
  and HS256 is refused. A direct identity never links by address either way, the
  relay may not deliver a direct issuer, and a relay identity does not link onto a
  direct one. Against a fake provider in the test: the source is offered by its
  label, the authorize URL carries the daemon's own PKCE challenge, the code
  exchanges into a member; a wrong `state`, someone else's verifier, or a `state`
  used once already is refused with no request reaching the token endpoint; a
  person no rule admits is refused after the exchange; a provider that is down
  makes the source unavailable.
- **A second step (`test_totp`; `netloop` `test_web_signin`,
  `test_device_signin`):** RFC 6238's SHA1 vectors, one step either side and no
  replay; base32; a sealed secret opens with its key and account only; the
  factor key is made 0600 and a file that is not one is refused. Through the
  pages: a right password on an account with TOTP shows the step page, a wrong
  code shows it again, the right one ends the sign-in, and neither the ticket nor
  the code is good twice; a recovery code, typed any way, works once; a sign-in
  waiting at its step when the password changes is refused; the password page
  changes nothing until the step; five wrong codes end the ticket; no factor key
  refuses the step; a device approval waits for its code ([AUTH.md](./AUTH.md) §8.6).
- **The identity apart from the data (`test_migrate`, `test_dbwriter`):**
  migration 0064 moves the identity's rows into its own database and drops them
  from the data; a fresh database beside a kept identity takes the kept one;
  the factor key is made once and kept in the identity, taken in from an older
  daemon's file (which goes), and not made anew while sealed second steps are
  kept; a database a newer daemon wrote is refused, before anything is written.
- **Setting the step up (`netloop` `test_web_signin`):** the page takes the
  password, then shows a key and a QR code; a wrong first code is refused, the
  right one turns the step on and shows ten recovery codes once, with a download
  link holding the same codes and a copy button whose script matches the hash
  the page names; a sign-in then
  asks for a code and takes a recovery code; a code turns it off and leaves no
  secret or code behind; `required` refuses an account with no step, `off` asks
  for none and closes the page.
- **Resetting a password (`test_dbwriter` `test_reset_credential`, `netloop`
  `test_reset_frame` and `test_web_signin`):** a member resets nobody and an
  admin no owner; the link sets a new password once, within its day, signs the
  account out everywhere and clears its second step when asked; over the wire an
  owner gets a 64-hex token and a member `FORBIDDEN`; the page refuses a token of
  the wrong shape, a mismatch, and a spent reset; opened with a sign-in's
  redirect it carries it and, the password set, goes on to that sign-in, and a
  redirect not a sign-in's is no link. A spent reset, opened from its link or
  from a code typed into a client, is called a reset and never a link. `client_core`: the reset text names
  the workspace and the code, and a link only where given. A reset sign-in
  opening the reset page through the client's tunnel is not tested.
- **Bringing a member back (`test_dbwriter` `test_enable_user`, `netloop`
  `test_reset_frame`):** only a removed member, only by whoever may remove them,
  not at the seat cap; with a reset with which they sign in again; over the
  wire, removed then back, the owner gets the link.
- **Sessions (`test_dbwriter` `test_session_policy`, `netloop`
  `test_revoke_one_session`):** a session lives the configured days; one unused
  past the idle limit is refused and deleted at its next use, one marked in use
  goes on; one device signed out on its own closes its connection and leaves
  the asker's, another user's session id changes nothing; a connection in use
  has its session's last_seen_ms written once the interval is up, an idle one
  does not (REQ-181, REQ-182).
- **An account's own address (`test_dbwriter` `test_set_email`):** set
  lower-cased, cleared, one address only; a provider's sign-in with the same
  address is somebody else; a provider's account keeps its provider's address.
- **Passkeys (`test_webauthn`; `netloop` `test_web_signin`):** the CBOR
  reader refuses truncation at every byte, indefinite lengths, reserved forms
  and nesting past its bound; registration and assertion against an in-process
  authenticator, refused for the wrong type, challenge, origin, relying party,
  a missing user-presence flag, a changed signature or data, another key, a
  counter that did not rise, and a field named twice. Through the pages, on a
  trusted name: a code allows adding one, the step page then offers it and it
  signs in once; the script is served with the hash the page names; off the
  trusted name none is offered and no script runs; turning the step off removes
  them.
- **Reconnect/backfill:** a connection opened after messages it missed issues
  `BACKFILL_REQUEST` and receives exactly the missed messages and a
  `BACKFILL_DONE` (`netloop`); a client whose connection drops connects again
  past its backoff on the held clock, presents its session and asks for what it
  missed after the newest message it holds (`client_core`
  `test_reconnect_frames`) (REQ-100/101).
- **Slow-backend isolation** (ARCH-69): no suite drives a download through a
  slow S3 endpoint while messages flow; what is tested is the transfer pool the
  blob work runs on (`test_xferpool`, §5 "Slow-backend isolation").
- **The HTTP stack through the loop** (`netloop` `test_http_stack`,
  ARCH-25/32): on a loop of its own, through the seam's raw HTTP connections,
  `/healthz` answers `OK` and every other path the landing page, on the health
  port's site, in plaintext; on the TLS port's site an HTTP client gets `404`
  and `405` where nothing is served; and the health port counts against the
  same per-address cap as the TLS port. A stalled request's `408` is the
  `ioloop` suite's, on both kinds of socket. That nothing answers the health
  port once the loop stops is not tested. The webhook post itself is
  `test_webhook_vertical`'s.

### 3.4 The web client

The browser build ([WEB.md](./WEB.md)) is built by `make build-web` (and `make build`),
which fetches Emscripten itself. Its objects follow their headers, as every
flavour's do (`-MMD -MP`, tools/make/libs.mk): a struct that grows would
otherwise leave the client mixing two layouts, which shows only as random
traps at run time.

The WebSocket transport itself is covered natively, in the `ioloop` suite's
`test_ioloop_websocket`, the I/O loop stepped on the test's thread: the upgrade's accept value and echoed subprotocol, HELLO's
answer in frames, a ping's pong, and an unmasked frame ending the connection.

---

## 4. Continuous integration

**Three suites** (§1), and the workflows call only the make commands
([MAKE.md](../MAKE.md)). A pull request runs the whole suite (`pr-test.yml`)
beside the policy checks (`pr-policy.yml`), the tree's layout among them
(`tools/policy/structure.sh`). The release-candidate
(`release-candidate.yml`) runs it once more on the tip it cuts, through
`test.yml`; the workflows and what each job covers are [CONTRIBUTING.md](./CONTRIBUTING.md) "CI".

**The release's artifacts** are built and checked by `make dist
PART=packages|image|windows|linux-client` (`tools/make/dist.mk`, the checks in
`tools/dist/`), in the release-candidate: `linux-client` in `test.yml`, after the
suite, the rest in `release-candidate.yml`'s `stage` job on the artifacts it
then stores. That is how a release is built, not a suite.

**`make test-rc`**, a job a part, runs on every pull request (`pr-test.yml`) and
in every release-candidate (`test.yml`). **`make test-nightly`**
runs in `nightly.yml` on `openchime/openchime`, one job a shard; its findings
are filed by `nightly-findings.yml` in the private repository (§2.2b). It
gates nothing.

Nothing is checked twice without a reason: each suite runs on the pull request,
again in the release-candidate on the tip it cuts, and under the sanitizers
(the threaded suites briefly in the release-candidate, every suite at night), which judge races and memory and not speed (§2.4); the release compiles with the same gcc as `make build`, so
there is no second release-compiler pass, and the daemon's release compile is
`stage`'s alone; and the conversation proof (§2.2c) is the one thing the
in-process suites cannot show, since they link the programs' code without
their `main()`.

Every job runs on `ubuntu-24.04`; the release builds there too (`stage`),
and its glibc 2.39 is the release binary's floor. The native build,
the tests use the runner's gcc, the release Ubuntu 24.04's gcc 12 and the
arm64 release its gcc 12 cross compiler, installed from the runner's packages; Emscripten and llvm-mingw are
fetched pinned by make ([VENDORS.md](./VENDORS.md) §2, "Toolchains"). The Linux GUI's
system development packages, and the headers SDL3's Linux build needs, come
from the runner's packages too, installed by `test.yml` beside the
tools it lacks (§1, "Prerequisites"). Everything runs non-interactively and
communicates pass/fail purely through exit codes.

**Audio.** `tests/test/audio.c` covers the **call relay** (`libs/openchimed/src/ocd/relay.c`),
driving it directly as the event loop does — forwarding, call isolation, the
address binding, revoke, the keepalive echo, a full call's fan-out and the
silence sweep. Echo cancellation is measured by the ERLE harness in
`tests/test/voice.c` ([AUDIO.md](./AUDIO.md) §6.4): a synthetic room
impulse response over a far-end signal, near-end speech mixed in, clock drift
injected by resampling one side, and ERLE in dB asserted.

**Speech.** `tools/dist/speech.sh` renders a sentence with read-aloud and
requires `openchimed --stt-hear` to hear its words, so each speech feature
checks the other by content, on the stripped release binary and the
installed `.deb` (`make dist PART=packages`). The speech suites (`tts_worker`,
`stt`, `ttskit`) run with their stub engines, and `voice` and `sttkit` run the
committed models on one fixture each (§2.2, "The references").

A new suite is its file (§2.1).

---

## 5. Capacity benchmark (REQ-210/211)

Measured answers to "how much memory does the daemon use, and how many
concurrent connections does it hold" — measured, not assumed. Reproduced by
`tools/manual/bench.sh`, which starts a daemon, drives it with the
`tools/manual/bench_load.c` load client and samples the daemon's resident memory
(`/proc/<pid>/status` `VmRSS`) while the load runs.

**Environment.** Localhost, single box, one daemon process (single-threaded net
loop + one DB-writer thread), mbedTLS, glibc. These are therefore an *upper
bound on latency* and a *lower bound on capacity per unit RAM*: a real
deployment on dedicated hardware with clients over a network sees no worse
memory behavior, and network latency dominates the sub-millisecond local
scheduling costs measured here.

### How to run

```
tools/manual/bench.sh                 # default: idle memory at 50, 100, 200 conns + latency
tools/manual/bench.sh 50 100 200 400  # custom connection counts
```

It bootstraps a set of local accounts (auth is a 19 MiB Argon2id, so it
keeps the count modest), starts a throwaway daemon, and prints a table of
connections vs. peak RSS vs. round-trip latency, tearing everything down after.

### Results

Measured on a 12-core WSL2 host, the fast build's daemon, two runs (`tools/manual/bench.sh
50 100 200`); figures vary run to run and by machine, so re-run it on the
machine in question:

| Metric | Value |
|--------|-------|
| Baseline daemon RSS (0 connections) | **~4 MB** |
| Peak RSS, 50 / 100 / 200 idle connections | ~50 / ~56 / ~64–67 MB |
| Added RSS per idle connection, 50 → 200 | **~90–110 KB** |
| Connection *setup* throughput | **~25–110 logins/sec**, by machine — not measured by the script: two auth threads at 18–70 ms an Argon2id (see bottleneck below) |

The jump from the baseline to the first figure is mostly sign-in, not
connections: each password sign-in holds a 19 MiB Argon2id buffer on the
two-thread auth pool, and the memory stays mapped after the burst. The script's
`kb_per_conn` column divides that jump by the connection count, so it reads high
at small counts; the slope between counts is the per-connection cost (mbedTLS
session buffers, the frame reassembler and the output buffer). The script's
latency line reports `sends=0`: its measurement does not run; the loop's
turn and client latency under load are below.

### What this means for capacity

Working from ~45 MB after a sign-in burst + ~100 KB per idle connection:

- **By memory:** `(256 − 45) MB ÷ 100 KB ≈ 2,000 idle connections` before RAM
  is the constraint in the lean profile (REQ-210). The development daemon
  runs under that ceiling locally in a systemd user scope — 256 MB, no swap,
  one CPU ([DEVELOPMENT.md](./DEVELOPMENT.md), "Local development
  environment") — an approximation of a small box, not a copy of one.
- **The fd cap:** `NETLOOP_MAX_FD = 4096` (a compile-time constant in
  `libs/openchimed/src/ocd/netloop.priv.h`) caps the daemon at ~4,000 connections whatever the RAM;
  that many idle connections need about 450 MB, so on a 256 MB box memory binds
  first.
- **Planning number:** budget **~1,000 concurrent connections** on a 256 MB box,
  reserving headroom for SQLite's page cache, attachment transfer buffers, and
  the per-connection output buffers that grow (up to a 1 MiB cap) while a
  connection drains a broadcast burst — the ~100 KB figure is measured on
  *idle* connections.

REQ-211 asks for a low-hundreds count of concurrent connections, enough for a
workspace of 50–100 people; a 256 MB box clears it several times over. At that
scale (~100–200 connections, under 70 MB in the runs above) the daemon is
nowhere near any limit.

Scaling further needs no architecture change (REQ-210): raise
`NETLOOP_MAX_FD` and move to the ~512 MB standard profile.

### The one bottleneck: connection setup

Steady-state connection *count* is cheap; connection *establishment* is not. Each
login runs an **Argon2id** password verification at OWASP's floor (19 MiB, two
passes, one lane: `OCD_PW_MEM_KIB` and its neighbours in `libs/openchimed/src/ocd/auth.h`), 18 ms
on a 12-core development machine and about 70 ms on a small box, on the
**two-thread auth pool** (ARCH-5): about 110 logins a second at the one end, 25
at the other.

This is a deliberate security cost paid once per login, not a memory or
steady-state limit: a box holding thousands of connections is fine, but a
**thundering-herd reconnect** (e.g. every client re-authenticating at once after
a daemon restart) drains at 25 to 110 a second: on a small box, two minutes for 3,000 clients.
It is a modest cost at REQ-211's low-hundreds scale, and session-token
reconnect (ARCH-58) skips the hash entirely, which is what a real reconnect
storm uses.

### Caveats

- Idle-connection memory; active fan-out uses more (bounded by the 1 MiB
  per-connection output cap and recoverable via reconnect + backfill).
- Localhost measurement — excludes real network RTT (which would dominate the
  low-single-millisecond local p50) and NIC/kernel socket-buffer memory under
  real load.
- These are point-in-time measurements, not a periodic large-scale soak test.

### Slow-backend isolation (ARCH-69)

A slow blob backend does not stall message delivery because blob work runs on
the transfer pool, never on the loop (ARCH-69); `test_xferpool` covers the
pool's ordering and its fire-and-forget jobs.

### Maintenance-pass overhead (ARCH-78)

Running the storage maintenance pass every 200 ms — 1500× more often than the
5-minute default — against the same load shows no measurable change in daemon
RSS, per-connection memory or round-trip latency.

### The event loop's turns (ARCH-22)

Measured with the daemon in process — writer, readers, auth pool, the event
loop with its I/O threads and call relay — driven by real TLS clients on
loopback through six loads: **chat** (100 connected, one posting 5/s),
**fanout** (100 connected, ten posting 2/s to all of them), **storm** (100 clients
connecting and signing in at once), **backfill** (20 clients each replaying 500
messages), **call** (ten on the relay at 50 audio packets/s, one sharing a screen
at ~300/s, beside 40 chatting) and **call-tcp** (the same with five of the ten on
the connection transport). For each, the loop's turn percentiles
(`ocd_netloop_stats`) beside what the clients measured. The harness is not in
the tree; a new measurement drives the same loads.

Measured on a 12-core WSL2 host, three runs of each, before the loop work and
after it (a turn is the work between one `epoll_wait` returning and the next):

| Load | Worst turn p99, before | Worst turn max, before | p99, after | max, after |
|---|---|---|---|---|
| chat | 6–16 ms | 18–43 ms | 0.1 ms | 0.8–1.8 ms |
| fanout | 3–5 ms | 15–25 ms | 0.1 ms | 0.5–1.8 ms |
| storm | 20–65 ms | 69–123 ms | 0.1 ms | 0.2–2.5 ms |
| backfill | 4–20 ms | 4–20 ms | 0.6–0.9 ms | 0.8–1.0 ms |
| call (relay now in the loop) | 4–7 ms | 4–7 ms | 1.3–1.5 ms | 2.1–2.6 ms |
| call-tcp (five of ten by the connection) | — | — | 0.5 ms | 1.2–1.4 ms |

The turn is short now because handshakes and encryption are on the I/O threads,
nothing is found by scanning the connection table, and a backfill is replayed a
slice at a time; the storm's worst turn was a hundred handshakes on the loop.

**Call media.** Relayed in the loop, audio's forwarding latency is the same as
it was from the separate process: p99 0.9–1.4 ms, against 1.3–2.0 ms before, and
video's 0.5–0.9 ms. With five of ten on the connection transport it is 1.2 ms.

**Memory.** The I/O threads and the auth pool add about a megabyte to the idle
daemon, fixed whatever the load (current figures under "Results" above). In a
build with read-aloud or voice input, measure with `OPENCHIME_TTS=off
OPENCHIME_STT=off`: the voice model's memory drowns every other figure.

**Client latency is the noisy measure on this host.** SEND→SEND_ACK and
SEND→BROADCAST are 4–7 ms at p50 throughout, but their p99 swings from 10 ms to
several hundred between identical runs while the host is loaded — and swung the
same way for the build before the I/O threads, run alternately with the one after.
The loop's own turn is the figure to compare.

### Harness conventions worth knowing

- `bench_load`'s read timeout is 180 s, so the Argon2id auth ramp
  (about 25 logins a second) is never the limit, and a short timeout would count
  slow-but-fine clients as connection failures.
- `tools/manual/bench.sh` prints the whole result line, `connections_ok=` included —
  a failed connection reports `rtt 0.00`, so hiding the count makes a degenerate
  run read like an outstanding result.
- The memory table reports **requested vs connected** and divides by the
  connections that actually established.

### Calls (REQ-305)

How full a call the daemon carries, and at what cost, is measured by
`tools/manual/call_bench.sh` with the `tools/manual/call_load.c` client. The
client plays each participant as a client does -- the client core with a
headless media engine, signed in on the daemon's page, its microphone a steady
tone, so it sends Opus at the normal frame rate, encrypted, through the relay --
fills one call a join at a time, and times each join until every participant
holds the keys of the epoch it began (ARCH-113). Optionally some share the
synthetic screen and some send the synthetic camera, and during the hold the
last participant leaves and joins again every so often, so rekeying goes on
under load. The script starts a development daemon (calls up to 32,
`OPENCHIME_DEV_CALL_MAX`), runs the client at each size, and reports the
daemon's CPU and peak resident memory over the hold, the relay's datagrams and
bytes per second in and out -- a development daemon logs the relay's traffic
every 5 s while anyone is in a call -- and the client's rekey times, loss and
jitter-buffer targets.

```
tools/manual/call_bench.sh                     # 10, 20 and 32 participants, this machine
PROFILE=lean tools/manual/call_bench.sh        # the daemon under the lean profile's ceiling
HOLD=120 SHARE=0 CAMERAS=4 CHURN=0 tools/manual/call_bench.sh 10 20
```

`PROFILE=lean` runs the daemon in a systemd user scope with 256 MB, no swap and
one CPU, as [DEVELOPMENT.md](./DEVELOPMENT.md) describes; the clients run
outside it. Everything is on loopback, so the network costs nothing and the
figures are the daemon's and the relay's alone. The results are in
[CALLS.md](./CALLS.md) §9.

### Speech models' memory

Read-aloud and voice input each load a model on first use and release it after
five idle minutes (`OCD_TTS_IDLE_SECS`, `OCD_STT_IDLE_SECS`). While one is loaded it
is most of the daemon's memory. Measured on a 256 MB Fly machine (about 210 MB
usable once the kernel takes its share), on the full build's daemon, sampling
`VmRSS` every 0.2 s; summaries are off by default and were not loaded:

| What the daemon did | Peak RSS | Free on the machine at the worst | Time |
|---|---|---|---|
| Idle | 23 MB | | |
| Read aloud a 138-character message | 145 MB | 33 MB | 12.7 s |
| Read aloud three full 120-character pieces | 168 MB | 23 MB | 100 s for 20 s of speech |
| Heard a 5 s segment | 147 MB | 22 MB | 1.1 s |
| Heard a 20 s segment, in one piece | 156 MB | 3 MB | 40 s |
| Heard a 30 s segment, in one piece | 162 MB | 3 MB | 413 s |

These rows were measured when both models ran on their previous engine. They now run in plain
C: in ttskit one render peaks at about 156 MB resident on a laptop core, about 86 MB of
it the model's mapped pages ([READ-ALOUD.md](./READ-ALOUD.md) §4), and in sttkit hearing a 6 s segment
peaks at about 53 MB, 40 MB of it the recognizer's mapped pages ([VOICE-INPUT.md](./VOICE-INPUT.md) §6);
neither yet measured on the 256 MB machine. Both models are mapped from their files and
used in place (`libs/openchimed/src/ocd/tts_data.c`; ttskit and sttkit read `voice.bin`'s and
`recognizer.bin`'s pages where they lie), so under pressure the kernel drops their
pages and reads them back rather than killing the daemon: memory stays under the
machine's, and the time goes instead. Nothing was killed in these runs. The
recognizer's working memory grows with what it hears at once, which is why the
long segments left nothing free; the daemon now hears a segment longer than
`OCD_STT_WINDOW_SECS` (6 s) in windows of at most that, each cut at the quietest
moment within `OCD_STT_CUT_SEARCH_MS` of its limit (`libs/openchimed/src/ocd/stt_worker.c`), so a
30 s segment holds no more at once than a 6 s one; the windowed figures are
not yet measured on the 256 MB machine. Read-aloud already renders a message in
pieces of at most 120 characters (`OCD_TTS_SEGMENT_CHARS`).

---

## 6. Running the daemon by hand

A development daemon on `127.0.0.1:8443`, loopback only (health `8080`, data
`/tmp/openchime-dev`, users alice/pw and bob/pw):

```sh
make build-daemon
OPENCHIME_MODE=development OPENCHIME_DATA_DIR=/tmp/openchime-dev OPENCHIME_PORT=8443 \
  OPENCHIME_HEALTH_PORT=8080 OPENCHIME_DEV_LOOPBACK=on \
  OPENCHIME_DEV_USERS='alice:pw:owner,bob:pw:member' build/openchimed
```

The federation wires — enrollment (ARCH-84), push (ARCH-85) and the OIDC relay
(ARCH-56/57) — are proven in-process by `test_enroll`, `test_push` and
`test_jwt`, against fixtures of the central side.

### The TUI by hand

No suite runs the interactive client. To connect it to a daemon by hand:

```sh
make build/openchime-tui
build/openchime-tui 127.0.0.1 8443             # <host> <port>: a device-code sign-in, or the browser
```

### Notes / gotchas

- **`OPENCHIME_DATA_DIR`** must be writable, or creatable. Outside the container the
  default `/data` is neither, and the daemon exits before `netloop: listening`.
- `demo_client` (`make build/manual/demo_client`) is the flexible black-box tool:
  `demo_client <host> <port> <user> <pass> token <apns|fcm> <tok> | send <channel> <text> | reply <channel> <parent> <text>`
  against a running daemon (its usage lists the rest).

## A death always leaves evidence

The client writes a crash report and a minidump from an unhandled-exception
filter (stacks, threads, modules and handles only — no data segments and no
memory the stacks point at, which hold session tokens and message text) — but a filter only runs if the process gets to run code on the way out,
and three classes of death do not. `__fastfail`, which the CRT's buffer-overrun
and heap-corruption checks raise, goes past every handler by design. A stack
overflow may have no stack left to run one on. `TerminateProcess` from outside
runs nothing at all. Any library installing its own filter after ours wins, too.
Each of those leaves a process that is simply gone, which is not a bug report.

So the **breadcrumb ring is a file-backed memory mapping**, not process memory.
Nothing has to run at death time: the pages are the file, and the memory manager
writes them back whatever killed us. A clean exit marks the ring and deletes it
at `WM_DESTROY`; anything that does not reach there leaves it behind, and the
next start turns it into a `postmortem-<pid>.txt` naming what the app was doing.
An absent fault address is itself the finding — it means no handler ran.

The CRT's two exits are routed in as well: `abort()` and an invalid-parameter
call both raise a real exception, so they produce the ordinary report
instead of vanishing.

## Symbolicating a Win32 crash

`make build` ships a **stripped** `build/openchime.exe` and keeps the
symbols beside it in `build/openchime.debug`, linked by a `.gnu_debuglink`. The
crash report the client writes carries a module-relative `rva=`, which stripping
does not move, so a crash is resolved without the shipped binary having symbols
in it:

```
tools/release/crash_resolve.sh 0xRVA        # or the crash-<pid>.txt itself
```

which reads the ImageBase with the toolchain's `objdump -p` and resolves the
address with its `addr2line` (llvm-symbolizer, which reads PE + DWARF; both in
`build/deps/llvm-mingw-*/bin`).

Keep the `.debug` file for any binary handed to somebody else; without it a
minidump from that build resolves to nothing.
