# The three suites (docs/details/TESTING.md), each found by folder.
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
$(foreach l,nnkit ttskit sttkit sumkit pdfkit,$(eval nightly_LIBS_$(l) := -O2))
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
# Where the nightly suites keep what they find and grow (tools/nightly/).
NIGHTLY_STORE := build/nightly-store

test: build/tests
	build/tests
	@tools/build/tested_tree.sh record tested

# The nightly suite: the conversation proof, the harness builds driven
# against the goldens in $(NIGHTLY_STORE)/goldens/ (tests/nightly/driver.h).
nightly: build
	tools/nightly/pdf_refs.sh
	build/pdf-compare --draw $(NIGHTLY_STORE)/pdf-refs build/deps/pdf-refs/mutool build/deps/pdf-refs/libpdfium.so
	build/pdf-compare --refs $(NIGHTLY_STORE)/pdf-refs $(NIGHTLY_STORE)/pdf-compare.txt && cat $(NIGHTLY_STORE)/pdf-compare.txt
	build/tests-nightly

# `make fuzzing MINUTES=<n> [HARNESS=<name>]` (docs/MAKE.md): every harness, or
# the one named, for that many minutes each; and the sanitizer passes, the
# test suite under ThreadSanitizer (`threads`) and under AddressSanitizer and
# UndefinedBehaviorSanitizer (`memory`), each named as a harness is.
FUZZ_MINUTES := 1 10 60
SANITIZERS   := threads memory
SAN_BIN_threads := build/tests-tsan
SAN_BIN_memory  := build/tests-asan
FUZZ_RUN     := $(if $(HARNESS),$(filter $(HARNESS),$(HARNESSES)),$(HARNESSES))
SAN_RUN      := $(if $(HARNESS),$(filter $(HARNESS),$(SANITIZERS)),$(SANITIZERS))
ifneq ($(filter fuzzing,$(MAKECMDGOALS)),)
ifneq ($(words $(MINUTES)):$(filter $(MINUTES),$(FUZZ_MINUTES)),1:$(MINUTES))
$(error make fuzzing: MINUTES is one of: $(FUZZ_MINUTES))
endif
ifneq ($(words $(HARNESS) $(FUZZ_RUN) $(SAN_RUN)),$(if $(HARNESS),2,$(words $(HARNESSES) $(SANITIZERS))))
$(error make fuzzing: HARNESS is one of: $(HARNESSES) $(SANITIZERS))
endif
endif
fuzzing: $(addprefix build/fuzz/,$(FUZZ_RUN)) build/fuzz-seeds $(foreach k,$(SAN_RUN),$(SAN_BIN_$(k)))
	$(foreach h,$(FUZZ_RUN),tools/nightly/fuzz.sh $(h) $(NIGHTLY_STORE) $$(( $(MINUTES) * 60 )) $(call oc_fuzz_dir,$(h)) $(wildcard $(call oc_fuzz_dir,$(h))/$(h).dict) &&) true
	$(foreach k,$(SAN_RUN),tools/nightly/sanitizer.sh $(NIGHTLY_STORE) $(k) &&) true
