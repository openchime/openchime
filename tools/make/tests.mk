# The three suites (docs/details/TESTING.md), each found by folder, and the
# three jobs that run them, one target each (below, "The suites").
#
# test and nightly: every tests/<suite>/*.c and libs/*/tests/<suite>/*.c but
# the runner, tests/<suite>/main.c, is a suite named for its file, defining
# int run_<name>_tests(void); the runner's table of them, suites.inc, is
# written by make. One binary each: build/tests and build/tests-nightly, and
# build/tests-tsan and build/tests-asan, the test suite under ThreadSanitizer
# and under AddressSanitizer and UndefinedBehaviorSanitizer.
# fuzzing: every tests/fuzzing/<harness>.c and libs/*/tests/fuzzing/<harness>.c
# is a harness, build/fuzz/<harness>, with <harness>.dict beside it as its
# dictionary when there is one.

# --- The nightly flavour ------------------------------------------------------------
# The test suite's compile, but for the platform the nightly suites check: the
# Linux desktop's own services (osnotify.linux.c, where the test suite takes
# osnotify.none.c).
nightly_DIR  := build/nightly
nightly_GEN_SRC_openchimed := $(TEST_GEN_SRC_openchimed)
nightly_CC   := $(test_CC)
nightly_AR   := $(AR)
nightly_PLAT := linux native
nightly_DEPS := $(test_DEPS)
$(foreach l,ocgui ocplat ocav sdltext,$(eval nightly_LIBS_$(l) = $$(LINUX_PKG_CFLAGS)))
$(foreach l,nnkit ttskit sttkit sumkit pdfkit segkit,$(eval nightly_LIBS_$(l) := -O2))
$(eval $(call oc_flavour,nightly))

comma := ,
ALL_LINK := $(filter-out ocgui,$(LIBS)) ocgui $(addprefix ext_,$(EXTERNALS))

# --- A test binary -------------------------------------------------------------------------
#   $(call oc_suite_bin,<binary>,<flavour>,<suite folder name>,<link flags>)
define oc_suite_bin
$(1)_SRC    := $$(sort $$(wildcard tests/$(3)/*.c libs/*/tests/$(3)/*.c))
$(1)_SUITES := $$(basename $$(notdir $$(filter-out tests/$(3)/main.c,$$($(1)_SRC))))
$(1)_OBJS   := $$(patsubst %.c,$$($(2)_DIR)/obj/%.o,$$($(1)_SRC))
$(1)_INC    := $$($(2)_DIR)/$(3)
$$($(1)_INC)/suites.inc: FORCE
	@mkdir -p $$(@D)
	@printf 'SUITE(%s)\n' $$($(1)_SUITES) | cmp -s - $$@ || printf 'SUITE(%s)\n' $$($(1)_SUITES) > $$@
$$($(2)_DIR)/obj/tests/$(3)/main.o: $$($(1)_INC)/suites.inc
$$($(1)_OBJS): $$($(2)_DIR)/obj/%.o: %.c $$($(2)_STAMP) | $$($(2)_DEPS)
	@mkdir -p $$(@D)
	$$($(2)_CC) -I$$($(1)_INC) $$(LINUX_PKG_CFLAGS) -MMD -MP -c $$< -o $$@
-include $$($(1)_OBJS:.o=.d)
$(1): $$($(1)_OBJS) $$(call oc_archives,$(2),$$(ALL_LINK)) $$(HOST_LIBS)
	@mkdir -p $$(@D)
	$$($(2)_CC) $$($(1)_OBJS) -Wl,--start-group $$(call oc_archives,$(2),$$(ALL_LINK)) -Wl,--end-group \
	    $$(HOST_LIBS) $$(LINUX_PKG_LIBS) $(4) $$(LINUX_SYS) -o $$@
endef
$(eval $(call oc_suite_bin,build/tests,test,test,))
$(eval $(call oc_suite_bin,build/tests-tsan,tsan,test,-fsanitize=thread))
$(eval $(call oc_suite_bin,build/tests-asan,asan,test,$(ASAN_SAN)))
$(eval $(call oc_suite_bin,build/tests-nightly,nightly,nightly,))

# The nightly suite's in-workspace app in WebAssembly (tests/nightly/data/poc_wasm.c):
# C with no libc (and no builtins, which would call it), built by the Emscripten clang the build fetches, and compiled
# into the nightly binary as its bytes. The test suite needs no such compiler:
# its modules are put together in memory (tests/test/wasm_mod.h).
build/nightly-wasm/poc.wasm: tests/nightly/data/poc_wasm.c | $(EMCC)
	@mkdir -p $(@D)
	$(EMSDK_DIR)/upstream/bin/clang --target=wasm32 -nostdlib -fno-builtin -O2 -mcpu=mvp -mbulk-memory -msign-ext -mmutable-globals \
	    -Wl,--no-entry -o $@ $<
$(nightly_DIR)/nightly/poc_wasm.h: build/nightly-wasm/poc.wasm tools/build/embed_res.sh
	@mkdir -p $(@D)
	tools/build/embed_res.sh $@ oc_poc_wasm=$<
$(nightly_DIR)/obj/tests/nightly/admin.o: $(nightly_DIR)/nightly/poc_wasm.h


# --- The fuzzing harnesses ---------------------------------------------------------------
# The project's harnesses and every submodule's (STRUCTURE.md §6.2), each
# named for its file; its dictionary and checked-in crashes sit beside it.
FUZZ_SRC  := $(sort $(wildcard tests/fuzzing/*.c libs/*/tests/fuzzing/*.c))
HARNESSES := $(basename $(notdir $(FUZZ_SRC)))
FUZZ_BINS := $(addprefix build/fuzz/,$(HARNESSES))
oc_fuzz_dir = $(patsubst %/,%,$(dir $(filter %/$(1).c,$(FUZZ_SRC))))
# Each links the daemon's archives, of which the linker takes what it fuzzes.
# The session harness drives the loop's own threads, so it wraps their start.
FUZZ_LDFLAGS_session := -Wl,--wrap=pthread_create
$(foreach s,$(FUZZ_SRC),$(eval build/fuzz/$(basename $(notdir $(s))): $(s)))
$(FUZZ_BINS): build/fuzz/%: $(call oc_archives,fuzz,$(DAEMON_LINK)) $(HOST_LIBS) $(fuzz_STAMP)
	@mkdir -p $(@D)
	$(FUZZ_CC) $(CSTD) $(WARN) $(TEST_SEAMS) -O1 -g -fsanitize=fuzzer $(FUZZ_SAN) $(COMMON_INC) $(HOST_INC) $(filter %.c,$^) \
	    -Wl,--start-group $(call oc_archives,fuzz,$(DAEMON_LINK)) -Wl,--end-group $(HOST_LIBS) $(FUZZ_LDFLAGS_$*) \
	    $(LINUX_SYS) -o $@
# The seed corpora (tools/nightly/seeds.c): what a harness with no grown
# corpus starts from.
build/fuzz-seeds: tools/nightly/seeds.c $(call oc_archives,host,ocwire occrypt ocsys pdfkit) $(HOST_LIBS)
	$(CC) $(CSTD) $(WARN) -O1 $(COMMON_INC) $(HOST_INC) $< -Wl,--start-group $(call oc_archives,host,ocwire occrypt ocsys pdfkit) \
	    -Wl,--end-group $(HOST_LIBS) $(LINUX_SYS) -o $@

build: build/tests build/tests-nightly $(FUZZ_BINS) build/fuzz-seeds build/pdf-compare

# pdfkit beside MuPDF and PDFium (tools/nightly/pdf_compare.c), which are fetched and
# built only by the nightly suite and are part of nothing that ships.
build/pdf-compare: tools/nightly/pdf_compare.c $(call oc_archives,host,pdfkit) $(HOST_LIBS)
	$(CC) $(CSTD) $(WARN) -O2 $(COMMON_INC) $(HOST_INC) $< -Wl,--start-group $(call oc_archives,host,pdfkit) -Wl,--end-group $(HOST_LIBS) $(LINUX_SYS) -ldl -o $@

# --- The suites ---------------------------------------------------------------------------
# One target for each job that runs tests (docs/MAKE.md, docs/details/TESTING.md),
# each run the same way by a person as by its workflow:
#   make test          the test suite: before every push, and on every pull request
#   make test-rc       the release-candidate's suite: the test suite, the
#                      end-to-end proof, the known-input replay and a short thread
#                      run; deterministic, and loud on a failure
#   make test-nightly  the nightly's: hours of fuzzing, and the whole test suite
#                      under each sanitizer; findings sealed, never printed
# and make test-baseline, which captures the end-to-end proof's baseline frames. Every length
# and every selection is fixed here; SHARD, the nightly's alone, is the one switch.

# Where the release-candidate and the nightly keep what they fetch, find and grow (tools/nightly/).
NIGHTLY_STORE := build/nightly-store
# The repository whose nightly grows the corpora the release-candidate replays.
CORPUS_REPO := openchime/openchime
# The release-candidate's thread run: the suites that drive threads of their
# own, under ThreadSanitizer, and how long it may take before it fails.
THREADS_SUITES  := ioloop netloop dbwriter client_core xferpool authpool tts_worker
THREADS_SECONDS := 180
# How long each of the nightly's fuzzing shards fuzzes: five hours.
NIGHTLY_FUZZ_SECONDS := 18000
# The nightly's shards: every harness, then the two sanitizer passes.
NIGHTLY_SHARDS := $(HARNESSES) threads memory
TSAN_ENV := TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1 suppressions=$(CURDIR)/tools/nightly/tsan.supp"

test: build/tests
	build/tests
	@tools/build/tested_tree.sh record tested

# The release-candidate's suite, in order: the test suite; the end-to-end
# proof (pdfkit beside MuPDF and PDFium, then the conversation proof against
# the baseline captured for this commit or its newest captured ancestor,
# fetched from the bucket); every harness over its
# checked-in crashes and the public nightly's latest corpus, with no new
# fuzzing (tools/nightly/replay.sh); and the threaded suites under
# ThreadSanitizer, failed when they pass THREADS_SECONDS.
test-rc: build build/tests-tsan
	build/tests
	tools/nightly/baseline.sh fetch $(NIGHTLY_STORE) $$(git rev-parse HEAD)
	tools/nightly/pdf_refs.sh
	build/pdf-compare --draw $(NIGHTLY_STORE)/pdf-refs build/deps/pdf-refs/mutool build/deps/pdf-refs/libpdfium.so
	build/pdf-compare --refs $(NIGHTLY_STORE)/pdf-refs $(NIGHTLY_STORE)/pdf-compare.txt && cat $(NIGHTLY_STORE)/pdf-compare.txt
	build/tests-nightly
	$(foreach h,$(HARNESSES),tools/nightly/restore.sh fuzzing-$(h) $(NIGHTLY_STORE) $(CORPUS_REPO) &&) true
	fail=0; for h in $(HARNESSES); do tools/nightly/replay.sh $$h $(NIGHTLY_STORE) || fail=1; done; exit $$fail
	$(TSAN_ENV) timeout $(THREADS_SECONDS) setarch $$(uname -m) -R build/tests-tsan $(THREADS_SUITES) || { \
	    rc=$$?; [ $$rc != 124 ] || echo "test-rc: the thread run took longer than $(THREADS_SECONDS)s" >&2; exit $$rc; }

# New baseline frames for the end-to-end proof, captured from this commit: the
# capture it would use now fetched first, when there is one, so the report names
# what changed; the conversation proof run to write the frames and their
# manifest, $(NIGHTLY_STORE)/baseline.manifest; then both uploaded as this
# commit's capture (tools/nightly/baseline.sh). Nothing is written to the tree.
test-baseline: build
	-tools/nightly/baseline.sh fetch $(NIGHTLY_STORE) $$(git rev-parse HEAD)
	build/tests-nightly --baseline
	tools/nightly/baseline.sh upload $(NIGHTLY_STORE) $$(git rev-parse HEAD)

# The nightly: `make test-nightly SHARD=list` names the shards; SHARD=<harness>
# fuzzes that harness for NIGHTLY_FUZZ_SECONDS; SHARD=threads and SHARD=memory
# run the whole test suite under ThreadSanitizer and under AddressSanitizer and
# UndefinedBehaviorSanitizer. Each then seals what it found (tools/nightly/seal.sh)
# and exits 0 whether or not it found something. With no SHARD, every fuzzing
# shard at once, sharing the machine's cores, for the same time, then both
# sanitizer passes.
ifneq ($(filter test-nightly,$(MAKECMDGOALS)),)
ifneq ($(SHARD),)
ifneq ($(words $(SHARD)):$(filter list $(NIGHTLY_SHARDS),$(SHARD)),1:$(SHARD))
$(error make test-nightly: SHARD is list or one of: $(NIGHTLY_SHARDS))
endif
endif
endif
oc_shard_needs = $(if $(filter threads,$(1)),build/tests-tsan,$(if $(filter memory,$(1)),build/tests-asan,build/fuzz/$(1) build/fuzz-seeds))
oc_fuzz_shard  = tools/nightly/fuzz.sh $(2) $(1) $(NIGHTLY_STORE) $(NIGHTLY_FUZZ_SECONDS) $(call oc_fuzz_dir,$(1)) $(wildcard $(call oc_fuzz_dir,$(1))/$(1).dict)
test-nightly: $(if $(filter list,$(SHARD)),,$(sort $(foreach s,$(or $(SHARD),$(NIGHTLY_SHARDS)),$(call oc_shard_needs,$(s)))))
ifeq ($(SHARD),list)
	@printf '%s\n' $(NIGHTLY_SHARDS)
else ifneq ($(filter threads memory,$(SHARD)),)
	tools/nightly/sanitizer.sh $(NIGHTLY_STORE) $(SHARD)
	tools/nightly/seal.sh $(NIGHTLY_STORE) $(SHARD)
else ifneq ($(SHARD),)
	$(call oc_fuzz_shard,$(SHARD),)
	tools/nightly/seal.sh $(NIGHTLY_STORE) $(SHARD)
else
	$(foreach h,$(HARNESSES),$(call oc_fuzz_shard,$(h),--shared) & ) wait
	$(foreach k,threads memory,tools/nightly/sanitizer.sh $(NIGHTLY_STORE) $(k) &&) true
	$(foreach s,$(NIGHTLY_SHARDS),tools/nightly/seal.sh $(NIGHTLY_STORE) $(s) &&) true
endif
