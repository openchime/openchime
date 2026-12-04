# OpenChime — Make

The make commands a person types. These are the only ones: every phony target
in the `Makefile` is one of them, and every other target is a file under
`build/`. The two exceptions are `locked`, which holds the build's lock, and
`FORCE`, which makes a file's rule run every time.

One build runs at a time on a machine: a second `make` waits for the first to
finish (`build/.lock`).

| Command | Does |
|---|---|
| `make build` | Builds everything: the daemon, the clients, the test binaries and the fuzzing harnesses; records the tree it built for the pre-push hook. `make` alone is `make build`. |
| `make test` | The test suite: builds `build/tests` alone, runs it, and records the tree it passed on for the pre-push hook, which also asks for a `make build` of the same tree. |
| `make nightly` | The nightly suite: builds, then runs `build/tests-nightly`, then the test suites under ThreadSanitizer, then under AddressSanitizer and UndefinedBehaviorSanitizer. |
| `make fuzzing` | The fuzzing suite: builds the fuzzing harnesses, then runs every one for `MINUTES` minutes, or the one `HARNESS` names. |
| `make clean` | Removes everything the build wrote, except `build/deps/` (the toolchains and vendored builds), the compiled speech models and the lock (`build/.lock`), which nothing removes. |
| `make dist` | Builds and checks one of the release's artifacts, the one `PART` names. |
| `make <file>` | Builds that one file and what it needs, e.g. `make build/tests` or `make build/openchimed`. |

One part of the build, alone:

| Command | Builds |
|---|---|
| `make build-daemon` | the daemon and the data beside it |
| `make build-tui` | the terminal clients (Linux and Windows) |
| `make build-gui` | the graphical clients (Linux and Windows) |
| `make build-web` | the web client |

## Switches

These are the only switches.

| Switch | Command | | Meaning |
|---|---|---|---|
| `PART=<part>` | `make dist` | required | the artifact: `packages`, `image`, `windows` or `linux-client` |
| `ARCH=<arch>` | `make dist` | optional | `x86_64` or `aarch64`; the machine's own by default |
| `PKG_VERSION=<n>` | `make dist` | optional | the release number the packages carry; `0` by default |
| `OC_BUILD_ID=<id>` | `make build`, `make dist` | optional | the build id the binaries report |
| `OC_BUILD_NUM=<n>` | `make dist` | optional | the Windows clients' build number |
| `MINUTES=<n>` | `make fuzzing` | required | the minutes each harness fuzzes: `1`, `10` or `60` |
| `HARNESS=<name>` | `make fuzzing` | optional | the one harness to run; every harness by default |

And in the environment:

| Variable | Read by | | Meaning |
|---|---|---|---|
| `OC_TEST_ONLY` | `build/tests`, `build/tests-nightly` | optional | the suites to run, by name; every suite by default |
| `OC_UI_VISIBLE` | `build/tests-nightly` | optional | `1`: the UI harness shows each client in a window; headless by default |
| `OC_UI_UPDATE` | `build/tests-nightly` | optional | `1`: the UI harness writes its references instead of comparing |
| `OC_UI_TRACE` | `build/tests-nightly` | optional | `1`: the UI harness prints each command and its answer |
| `OC_UI_HOST` | `build/tests-nightly` | optional | the address the UI harness meets the client on; WSL's own by default |
