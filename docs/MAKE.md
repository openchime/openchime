# OpenChime — Make

The make commands a person types. These are the only ones: every phony target
in the `Makefile` is one of them, and every other target is a file under
`build/`. The two exceptions are `locked`, which holds the build's lock, and
`FORCE`, which makes a file's rule run every time.

One build runs at a time on a machine: a second `make` waits for the first to
finish (`build/.lock`).

| Command | Does |
|---|---|
| `make build` | Builds everything: the daemon, the clients, their harness builds (`build/harness/`), the test binaries and the fuzzing harnesses; records the tree it built for the pre-push hook. `make` alone is `make build`. |
| `make test` | The pull request's suite: builds `build/tests` alone, runs it, and records the tree it passed on for the pre-push hook, which also asks for a `make build` of the same tree. |
| `make test-rc` | The release-candidate's suite: the test suite; the end-to-end proof against the baseline captured for the commit or its newest captured ancestor, fetched from the bucket; every fuzzing harness over its checked-in crashes and the latest corpus, with no new fuzzing; and the threaded suites under ThreadSanitizer, for at most 180 seconds. A failure prints its report. |
| `make test-nightly` | The nightly's suite: every fuzzing harness for five hours from its grown corpus, and the whole test suite under ThreadSanitizer and under AddressSanitizer and UndefinedBehaviorSanitizer. Findings are sealed, never printed, and it exits 0 either way. `SHARD` runs one part. |
| `make test-baseline` | Captures a new baseline for the end-to-end proof and uploads the frames and their manifest to the bucket as the commit's capture; it writes nothing to the tree. Run only by `test-baseline.yml`, on `staging`'s tip, on the runner `make test-rc` compares on ([TESTING.md](details/TESTING.md) §2.2c). |
| `make clean` | Removes everything the build wrote, except `build/deps/` (the toolchains and vendored builds), the compiled speech models and the lock (`build/.lock`), which nothing removes. |
| `make dist` | Builds and checks one of the release's artifacts, the one `PART` names. |
| `make <file>` | Builds that one file and what it needs, e.g. `make build/tests` or `make build/openchimed`. |

`make test`, `make test-rc` and `make test-nightly` are the three jobs that
run tests, one each: a pull request, a release-candidate and the nightly
([TESTING.md](./details/TESTING.md)). Each workflow runs its command, and a
person runs the same one to get the same result.

One part of the build, alone:

| Command | Builds |
|---|---|
| `make build-daemon` | the daemon and the data beside it |
| `make build-tui` | the terminal clients (Linux and Windows) |
| `make build-gui` | the graphical clients (Linux and Windows) |
| `make build-web` | the web client |

## Switches

These are the only switches. No command reads an environment variable of its
own.

| Switch | Command | | Meaning |
|---|---|---|---|
| `PART=<part>` | `make dist` | required | the artifact: `packages`, `image`, `windows`, `linux-client` or `api-spec` (the Pulse API's description, `build/dist/api/`; [API.md](details/API.md) §12) |
| `ARCH=<arch>` | `make dist` | optional | `x86_64` or `aarch64`; the machine's own by default |
| `PKG_VERSION=<n>` | `make dist` | optional | the release number the packages carry; `0` by default |
| `OC_BUILD_ID=<id>` | `make build`, `make dist` | optional | the build id the binaries report |
| `OC_BUILD_NUM=<n>` | `make dist` | optional | the Windows clients' build number |
| `SHARD=<shard>` | `make test-nightly` | optional | `list` prints the shards; a harness's name, `threads` or `memory` runs that one; every shard by default, the harnesses at once sharing the machine's cores |

## What `make test-rc` needs

Beyond `make build`'s tools: a clang with libFuzzer (`libclang-rt-18-dev`),
`setarch`, rclone with an `oc-baseline` remote whose root is the bucket that
holds `baseline/`, and `gh` signed in, which reads the public nightly's corpora.
Without either it stops, saying what to set.
