# What a person types here:
#   make build        the build, also a bare `make`: every feature, every client and the test programs
#   make test         the suite: before every push, and once in the release-candidate
#   make dist         one of the release's artifacts built and checked, PART=<part> (release-candidate, CI only)
#   make build-nightly        the nightly suite's fuzzing harnesses and ThreadSanitizer test binary
#   make test-nightly         one night's fuzzing (HARNESS=<harness>) or ThreadSanitizer (PART=threads)
#   make print-fuzz-harnesses the harnesses, for the nightly run's matrix
#   make run          a dev daemon on 127.0.0.1:8443, alice/bob, and the Linux TUI
#   make test-ui      the UI harness: the Windows client driven against a real daemon (local only)
#   make linux-gui    the Linux GUI, build/openchime-gui (needs development packages: mk/linux.mk)
#   make clean        everything built, except the downloaded speech models
#   make distclean    everything built, and the remembered configuration
# The suite, what it runs and where, is docs/details/TESTING.md; each test is a
# script in scripts/test/suite/ that `make test` calls, the release's checks
# are scripts/dist/ (`make dist`), the nightly suite's are scripts/nightly/
# (`make test-nightly`), and the workflows call only the targets.
#
# There is one build: what a box is for -- a deployment, the tests and
# harnesses, the public demo -- is OPENCHIME_MODE when it runs (CONFIG.md).
#
# `make build` and `make test` build exactly one configuration, whatever was
# asked before: every feature. Every build compiles in parallel, as many files at once as
# the machine's CPUs and memory allow (scripts/build/jobs.sh), and only one
# build runs on a machine at a time (below, and docs/details/TESTING.md, "One
# build at a time"). Anything
# else is built by its path, and takes the switches below: `make openchimed
# TTS=1` (the daemon with read-aloud), `make build/openchime-tui` (the Linux
# TUI), `make build/web/openchime.js` (the web client). The daemon's switches
# are remembered: build/.features keeps the ones used, so a later `make
# openchimed` or `make run` builds the same daemon, until `make distclean`.
# `make build` and `make test` neither read it nor change it. With
# ARCH=aarch64, the daemon cross-built for arm64 into build/aarch64/; with
# RELEASE=1, the host's as the release builds it (gcc 12, stripped). Neither is
# remembered.
#
# Every toolchain the clients need -- Emscripten, llvm-mingw for Windows -- is
# fetched pinned on first use (mk/toolchains.mk), so `make build` needs only
# cc, cmake, python3, git, curl, xz, bzip2 and nasm installed, and for the arm64
# daemon Ubuntu's cross compiler.
#
# Tool binaries are built by their path (make build/demo_client,
# build/bench_load, build/tts_pack, build/s3_smoke, build/e2e_client,
# build/fuzz/<harness>, build/fuzz/seeds, build/sdltext_test,
# build/sdltext_test.exe, build/linux_gui_test). The rules live in
# mk/, one file per concern; scripts/test/suite/make_targets.sh keeps the typed
# targets (the list above and PUBLIC/INTERNAL) in step, not this tool list.
PUBLIC   := build test test-ui dist build-nightly test-nightly print-fuzz-harnesses run linux-gui clean distclean
INTERNAL := daemon suite-build suite-test suite-suites suite-checks build-dir linux windows web FORCE dist-build-packages dist-build-image dist-build-windows dist-build-linux-client dist-check-packages dist-check-image dist-check-windows dist-check-linux-client clean-run run-build

# --- One build at a time (docs/details/TESTING.md, "One build at a time") --------------
# Compiles in parallel: the job count is the smaller of the CPUs and the
# memory in GiB (scripts/build/jobs.sh), so a small machine is not run out of
# memory. A -j on the command line wins. The vendored libraries' builds take
# the same count (scripts/build/*.sh), and so does Emscripten for its own
# system libraries.
OC_JOBS := $(shell scripts/build/jobs.sh)
# Set once, in the top make; every make below shares its job server.
ifeq ($(MAKELEVEL),0)
ifeq ($(filter -j%,$(MAKEFLAGS)),)
MAKEFLAGS += -j$(OC_JOBS)
endif
endif
export OC_JOBS
export EMCC_CORES := $(OC_JOBS)

# Whatever goals were asked for are made inside ONE run of
# scripts/test/lib/clean_run.sh: it takes the machine's build lock, fails the
# run if two compiles ever run at once, and leaves nothing the run started
# running. So a build by path (make openchimed TTS=1, the `make daemon` a
# harness runs) is held to the same rules as make build and make test. A make
# started inside a run (OC_CLEAN_RUN is the run's mark, in the environment)
# does not start another, and a dry run (make -n) takes no lock and runs
# nothing. `make run` builds inside the run and starts the daemon after it has
# ended, so a daemon left serving does not hold the lock.
OC_DRY_RUN := $(findstring n,$(firstword -$(MAKEFLAGS)))
ifeq ($(OC_CLEAN_RUN)$(OC_DRY_RUN),)
OC_GOALS := $(filter-out clean-run,$(or $(MAKECMDGOALS),build))
.PHONY: $(OC_GOALS) clean-run
$(OC_GOALS): clean-run ; @:
clean-run:
	+@scripts/test/lib/clean_run.sh $(MAKE) --no-print-directory $(patsubst run,run-build,$(OC_GOALS))
	$(if $(filter run,$(OC_GOALS)),+@OC_CLEAN_RUN=ended $(MAKE) --no-print-directory run)
else
.PHONY: $(PUBLIC) $(INTERNAL)

CC ?= cc

# -Werror, everywhere, always: a warning is a build failure, not a note in the
# scroll-back. The escape hatch is per-file and visible: -Wno-<thing> on one
# target, here, with a comment saying why; there is no global opt-out.
WARN_CFLAGS := -Wall -Wextra -Werror
CFLAGS ?= -std=c99 -D_GNU_SOURCE -O2
# APPENDED, not folded into the ?= above, and that is the whole point. `CFLAGS ?=`
# is one `make CFLAGS=...` away from being replaced wholesale -- and the full
# build does pass variables on the command line (RELEASE, ARCH, OC_BUILD_ID), so the one
# build that must not carry warnings is exactly the one best placed to drop the
# flag that forbids them. `override` is what makes this hold: a plain `+=` still
# loses to a command-line assignment, which is precisely the case being guarded.
override CFLAGS += $(WARN_CFLAGS)
LDFLAGS ?= -lpthread -lm   # -lm: SQLite FTS5 ranking (bm25) calls log()

# The default goal, stated rather than inherited from whichever rule happens to
# appear first. Without this, adding a rule above `build:` silently makes that
# rule what a bare `make` builds.
.DEFAULT_GOAL := build

# --- Features -----------------------------------------------------------------
# What the daemon is built with. All off by default, and always off in `make
# build`: read-aloud (TTS) needs Opus and the voice model's data
# (ttskit/data/); voice input (STT) needs the recognizer's data
# (sttkit/data/); summaries (SUM) need
# nothing beyond the tree; the web client (WEB) needs Emscripten and a wasm build of SDL3 and
# the codecs; the export of a video message (EXPORT, ARCH-135) needs libavc and
# LAME (third_party/), built here; recording calls (CALLREC, CALLS.md §8) needs
# libvpx and libopus, built here. `make build` turns them all on. EXPORT=1
# only carries the codecs: the daemon exports nothing until its operator turns
# OPENCHIME_H264_EXPORT on. CALLREC=1 carries them too: calls are recorded
# unless an admin turns OPENCHIME_CALL_RECORDING off.
#
# The switches are remembered: build/.features holds the values of the last
# run, is read back at the top of the next, and a value given on the command
# line wins over it (make's own precedence). Rewritten only when a value
# changes; `make distclean` forgets it. REMEMBER=0 neither reads nor writes
# it, and is what the suite targets (build, test) and the release's (dist)
# and the makes they start run with: `make build` and `make test` leave it as
# it was, and nothing in CI depends on it.
#
# What the objects were compiled with is a different file, FEATURES_STAMP,
# beside them: rewritten whenever the switches differ from the last build's,
# remembered or not, so a build with other switches recompiles what they
# change, and nothing compiled one way is linked into a build asked for
# another.
REMEMBER ?= $(if $(filter build test suite-% dist%,$(or $(MAKECMDGOALS),build)),0,1)
FEATURES := build/.features
ifeq ($(REMEMBER),1)
-include $(FEATURES)
endif
TTS ?= 0
STT ?= 0
SUM ?= 0
WEB ?= 0
EXPORT ?= 0
CALLREC ?= 0
# The architecture and the release compiler are NOT remembered: `make
# ARCH=aarch64` cross-builds the daemon for arm64 (build only: nothing here can
# run it) with aarch64-linux-gnu-gcc-12 into build/aarch64/, and `make RELEASE=1`
# builds the host's with gcc-12 as the release does; both are a choice made per
# invocation, and a plain `make openchimed` is the host's daemon again
# (mk/toolchains.mk).
HOST_ARCH := $(shell uname -m)
ARCH    ?= $(HOST_ARCH)
RELEASE ?= 0
FEATURES_NOW := TTS=$(TTS) STT=$(STT) SUM=$(SUM) WEB=$(WEB) EXPORT=$(EXPORT) CALLREC=$(CALLREC)
ifeq ($(REMEMBER),1)
$(FEATURES): FORCE | build-dir
	@printf '%s\n' $(FEATURES_NOW) | cmp -s - $@ || printf '%s\n' $(FEATURES_NOW) > $@
endif

# Build identity (ARCH-20). A release build passes the short commit it is
# building (OC_BUILD_ID=a30809b), which is what `--version` and the startup
# log say; a source build leaves it unset and reports "dev". A release number
# is a label assigned to a build id afterwards (docs/details/UPGRADING.md) and is
# never compiled in. The daemon, the TUI and both GUI clients take it, through
# shared/build_id.h; the tests link the same objects and have no use for it.
OC_BUILD_ID ?=
ifneq ($(OC_BUILD_ID),)
VERSION_DEF := -DOC_BUILD_ID='"$(OC_BUILD_ID)"'
else
VERSION_DEF :=
endif
# The build id as a file, rewritten only when it changes, so every binary that
# compiles it in is rebuilt when the id is not the one it was compiled with
# (and the web client's one object that says it, About OpenChime).
BUILD_ID_STAMP := build/.build_id
$(BUILD_ID_STAMP): FORCE | build-dir
	@printf '%s\n' '$(OC_BUILD_ID)' | cmp -s - $@ || printf '%s\n' '$(OC_BUILD_ID)' > $@

FORCE:
# The directory, as an order-only prerequisite.
build-dir:
	@mkdir -p build

# The rules, one file per concern. The order matters only in that each file
# uses what the ones before it name.
include mk/toolchains.mk
# The compiler the build/ outputs were made with. Without it `make CC=clang test`
# after a gcc build finds build/tests up to date and runs the gcc binary; with it,
# a different $(CC) rebuilds what it compiles. Rewritten only when $(CC) changes,
# so an unchanged compiler rebuilds nothing. After mk/toolchains.mk, which may
# have chosen the compiler and the build directory.
CC_STAMP := build$(BUILD_SUFFIX)/.cc
$(CC_STAMP): FORCE | build-dir
	@mkdir -p $(dir $@)
	@echo '$(CC)' | cmp -s - $@ || echo '$(CC)' > $@
include mk/sources.mk
# The switches the objects in $(OBJ_DIR) were compiled with (Features, above):
# set by mk/sources.mk's OBJ_DIR, so a build of its own (the host daemon a
# cross build writes its manifests with) keeps its own.
FEATURES_STAMP ?= $(OBJ_DIR)/.features
$(FEATURES_STAMP): FORCE | build-dir
	@mkdir -p $(dir $@)
	@printf '%s\n' $(FEATURES_NOW) | cmp -s - $@ || printf '%s\n' $(FEATURES_NOW) > $@
include mk/vendor.mk
include mk/daemon.mk
include mk/web.mk
include mk/linux.mk
include mk/windows.mk
include mk/tests.mk
include mk/dist.mk
include mk/nightly.mk

# --- The build and the suite (docs/details/TESTING.md) -------------------------------
# One configuration, whatever was asked or remembered: the daemon with every
# feature, the Linux TUI and GUI, the web client and the Windows clients, and
# the test programs beside them. A make of its own, with the switches on its
# command line and REMEMBER=0, so build/.features is neither read nor
# rewritten. The same locally and in CI. It compiles in parallel, as every
# build here does (OC_JOBS, at the top).
SUITE_SWITCHES := TTS=1 STT=1 SUM=1 WEB=1 EXPORT=1 CALLREC=1
SUITE_MAKE = $(MAKE) --no-print-directory REMEMBER=0 $(SUITE_SWITCHES)
# A switch given to them is not taken, and they say so.
SUITE_IGNORED = $(strip $(foreach v,TTS STT SUM WEB EXPORT CALLREC,$(if $(filter command line,$(origin $(v))),$(v))))
build test:
	$(if $(SUITE_IGNORED),@echo "make $@: $(SUITE_IGNORED) not taken: the build is one configuration; make openchimed or make run takes them" >&2)
	@scripts/test/lib/step.sh --start
	+@OC_STEP_T0=$$(( $$(date +%s%N) / 1000000 )) $(SUITE_MAKE) suite-$(if $(filter test,$@),test,build)
# The Linux GUI and its test programs need system development packages
# (mk/linux.mk, docs/details/DEVELOPMENT.md).
# The web client first: its compile of the application and its link are the
# longest single steps, so starting them first lets the rest build beside them.
# The nightly suite's fuzz harnesses are built too, not run: one that no longer
# builds fails here, before a push, not in the night.
suite-build: $(WEB_DIR)/openchime.js daemon linux linux-gui windows \
             $(TEST_BIN) build/e2e_client build/demo_client build/sdltext_test build/linux_gui_test \
             $(patsubst %,build/fuzz/%,$(FUZZ_HARNESSES))

# The daemon with the switches in force and, beside it, the data its
# read-aloud and voice input need (none without them): what `make run`, the
# suite and the manual harnesses (tools/) build.
daemon: $(BIN) $(TTS_DATA) $(STT_DATA)

# One-shot local dev server: builds the daemon (with the remembered switches),
# the data its read-aloud and voice input need, and the Linux TUI, and runs the
# daemon on port 8443 (health 8080) with sane paths + bootstrap users
# (alice/pw, bob/pw).
# It listens on 127.0.0.1 only (OPENCHIME_DEV_LOOPBACK=on), so its fixed
# passwords are not reachable from the network. Connect from another terminal:
# build/openchime-tui 127.0.0.1 8443, then sign in as alice/pw
#
# LEAN=1 runs the same daemon under the lean profile's ceiling (ARCH-4,
# REQ-210): 256 MB with no swap and one CPU, in a transient systemd user scope,
# so running out of memory ends in the kill a small box gives rather than
# swapping. An approximation of a small machine, not a copy of one. Where no
# user scope can be made it stops and says so; it never runs unconstrained.
LEAN ?= 0
LEAN_SCOPE := systemd-run --user --scope --quiet -p MemoryMax=256M -p MemorySwapMax=0 -p CPUQuota=100%
# The probe reads the limits back from inside a scope: systemd accepts a limit
# for a controller the user manager was not delegated and applies nothing, so
# a scope that starts proves nothing. 268435456 is 256M; "100000 100000" one CPU.
LEAN_PROBE := sh -c 'cg=$$(sed -n "s/^0:://p" /proc/self/cgroup); \
	[ "$$(cat /sys/fs/cgroup$$cg/memory.max 2>/dev/null)" = 268435456 ] && \
	[ "$$(cat /sys/fs/cgroup$$cg/memory.swap.max 2>/dev/null)" = 0 ] && \
	[ "$$(cat /sys/fs/cgroup$$cg/cpu.max 2>/dev/null)" = "100000 100000" ]'
run-build: daemon $(TUI_BIN)
run: run-build
	@mkdir -p /tmp/openchime-dev
	@if [ "$(LEAN)" = 1 ] && ! $(LEAN_SCOPE) $(LEAN_PROBE) >/dev/null 2>&1; then \
	   echo "make run LEAN=1: cannot create a systemd user scope here (no systemd, no user session, or cgroup v2 delegation of the memory and cpu controllers missing)." >&2; \
	   echo "The daemon was not started: it would have run without the limits. Run it on a host with a systemd user session, or in a 256 MB, one-CPU VM or container; or run make run without LEAN." >&2; \
	   exit 1; \
	 fi
	@echo "openchime dev daemon -> 127.0.0.1:8443, loopback only  (users: alice/pw, bob/pw)"
	@[ "$(LEAN)" != 1 ] || echo "lean profile: MemoryMax=256M, MemorySwapMax=0, CPUQuota=100% (one CPU), in a systemd user scope"
	@echo "connect: build/openchime-tui 127.0.0.1 8443  (sign in as alice/pw)"
	@OPENCHIME_MODE=development OPENCHIME_DATA_DIR=/tmp/openchime-dev OPENCHIME_PORT=8443 OPENCHIME_HEALTH_PORT=8080 \
	 OPENCHIME_DEV_LOOPBACK=on OPENCHIME_DEV_USERS="alice:pw:owner,bob:pw:member" $(if $(filter 1,$(LEAN)),$(LEAN_SCOPE) -- )./$(BIN)

# Everything built. `distclean` removes the remembered features too, and what
# summaries were once built with, when a checkout still holds it: llama.cpp's
# build (third_party/llamacpp-*) and its source tarball. Nothing else under
# third_party/ is touched.
clean:
	rm -f $(BIN)
	find build -mindepth 1 -maxdepth 1 ! -name .features -exec rm -rf {} + 2>/dev/null || true

distclean:
	rm -f $(BIN)
	rm -rf build
	@for p in third_party/llamacpp-* third_party/llama.cpp-*.tar.gz; do \
	   [ -e "$$p" ] || continue; echo "distclean: removing $$p (llama.cpp, no longer built)"; rm -rf "$$p"; \
	 done

endif   # the goals, inside a run of scripts/test/lib/clean_run.sh (the top of this file)
