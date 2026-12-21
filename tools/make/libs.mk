# The submodules (docs/STRUCTURE.md §3), found by folder: every
# libs/<name>/src/<namespace>/*.c, compiled once per flavour into an archive,
# build/<flavour>/lib/lib<name>.a. A program links the archives it needs and
# the linker takes from each only what is used.
#
# A flavour is one way of compiling: a compiler, its flags and its platform.
# A source whose last part names a platform (docs/STRUCTURE.md §4,
# <stem>.<platform>.c) is compiled only where its platform is in the
# flavour's list, and of a stem's platform sources, only those of the first
# platform in the list that the stem has: the tests take osnotify.none.c,
# the Linux client osnotify.linux.c.

LIBS      := $(notdir $(wildcard libs/*))
# What pdfkit draws with that a PDF may leave out, compiled in a file each: the faces
# that stand in for the standard 14, and Adobe's CMaps.
PDF_RES   := $(sort $(wildcard external/fonts/Liberation*.ttf)) external/fonts/NotoSansSymbols2-Regular.ttf libs/pdfkit/data/cmaps.bin
PLATFORMS := linux win32 web native none
LIB_INC   := $(foreach l,$(LIBS),-Ilibs/$(l)/src)

# Per submodule, in every flavour:
# the kits' float arithmetic in the order written (no fused multiply-add), so
# x86-64 and arm64 give the same results;
KIT_FLAGS := -ffp-contract=off
LIB_FLAGS_nnkit  := $(KIT_FLAGS)
LIB_FLAGS_ttskit := $(KIT_FLAGS)
LIB_FLAGS_sttkit := $(KIT_FLAGS)
LIB_FLAGS_sumkit := $(KIT_FLAGS)
LIB_FLAGS_pdfkit := $(KIT_FLAGS)
LIB_FLAGS_segkit := $(KIT_FLAGS)
# wasmkit is the one submodule that sees WAMR's headers (external/wamr).
LIB_FLAGS_wasmkit := -Iexternal/wamr/core/iwasm/include
# pykit is the one submodule that sees MicroPython's (external/micropython), as
# the system's: their warnings are not ours to fix.
LIB_FLAGS_pykit := -std=gnu11 $(subst -I$(MPY),-isystem $(MPY),$(MPY_INC))
LIB_DEPS_pykit  := $(MPY_HDRS)
# the clients' calls whose result is not needed (write to a wake pipe), and,
# in the graphical client, snprintf into a fixed field that may cut a label
# and an if-chain laid out as a table.
LIB_FLAGS_octui  := -Wno-unused-result
LIB_FLAGS_tuikit := -Wno-unused-result
LIB_FLAGS_ocgui  := -Wno-unused-result -Wno-format-truncation -Wno-misleading-indentation
LIB_FLAGS_ocplat := -Wno-unused-result -Wno-format-truncation
LIB_FLAGS_sdltext := -Wno-unused-result

# The system packages the Linux sources of a submodule compile against.
LINUX_PKGS_ocgui   := gio-2.0
LINUX_PKGS_ocplat  := gio-2.0 libsecret-1
LINUX_PKGS_ocav    := gio-2.0 libpipewire-0.3
LINUX_PKGS_sdltext := freetype2 harfbuzz fontconfig
LINUX_PKGS := gio-2.0 libsecret-1 libpipewire-0.3 freetype2 harfbuzz fontconfig
LINUX_PKG_CFLAGS = $(eval LINUX_PKG_CFLAGS := $(shell pkg-config --cflags $(LINUX_PKGS) 2>/dev/null))$(LINUX_PKG_CFLAGS)
LINUX_PKG_LIBS   = $(eval LINUX_PKG_LIBS := $(shell pkg-config --libs $(LINUX_PKGS) 2>/dev/null))$(LINUX_PKG_LIBS)
build/.linux_pkgs: FORCE
	$(call oc_need_pkgs,the Linux sources,$(LINUX_PKGS))
	@touch $@

# The generated sources: the daemon's resources, compiled in
# (tools/make/programs.mk), and the root certificates every TLS client
# verifies against, from curl's extract of Mozilla's (ocn/tls.h).
GEN := build/gen
GEN_SRC_openchimed := $(GEN)/webapp_res.c $(GEN)/widget_res.c $(GEN)/pw_common.c $(GEN)/callrec_font.c
GEN_SRC_ocnet      := $(GEN)/ca_roots.c
GEN_SRC_ocapp      := $(GEN)/eff_words.c
GEN_SRC_ocgui      := $(GEN)/help_table.c
GEN_SRC_octext     := $(GEN)/spell_words.c
GEN_SRC_segkit     := $(GEN)/segment_res.c
GEN_SRC_pdfkit     := $(patsubst %,$(GEN)/pdf_%.c,$(basename $(notdir $(PDF_RES))))
# The test builds (F_GEN_SRC_openchimed) embed a stand-in for the web client's
# loader and for the widget, so a test build never waits on Emscripten or a download: the suites serve the page
# and a loader, and make their own wasm where they serve one.
TEST_GEN_SRC_openchimed := $(GEN)/webapp_res_test.c $(GEN)/widget_res_test.c $(GEN)/pw_common.c $(GEN)/callrec_font.c
$(GEN)/ca_roots.c: external/ca-roots/cacert.pem tools/build/embed_res.sh tools/make/libs.mk
	@mkdir -p $(@D)
	tools/build/embed_res.sh $@ ocn_ca_roots_pem=external/ca-roots/cacert.pem
# The person-segmentation model the clients blur a camera's background with
# (segkit.h), compiled in.
$(GEN)/segment_res.c: libs/segkit/data/segment.bin tools/build/embed_res.sh
	@mkdir -p $(@D)
	tools/build/embed_res.sh $@ sg_segment_bin=libs/segkit/data/segment.bin
# The words spellcheck knows (oct/spell.h): SCOWL's English, American and
# British lists to size 60, as published (external/scowl/), derived by
# tools/build/spell_words.sh and compiled in.
SCOWL_LISTS := $(sort $(wildcard external/scowl/final/*))
$(GEN)/spell_words.txt: $(SCOWL_LISTS) tools/build/spell_words.sh
	@mkdir -p $(@D)
	tools/build/spell_words.sh $@ $(SCOWL_LISTS)
$(GEN)/spell_words.c: $(GEN)/spell_words.txt tools/build/embed_res.sh
	@mkdir -p $(@D)
	tools/build/embed_res.sh $@ oct_spell_words=$(GEN)/spell_words.txt

define oc_pdf_res
$(GEN)/pdf_$(basename $(notdir $(1))).c: $(1) tools/build/embed_res.sh
	@mkdir -p $$(@D)
	tools/build/embed_res.sh $$@ pk_res_$(subst -,_,$(basename $(notdir $(1))))=$(1)
endef
$(foreach r,$(PDF_RES),$(eval $(call oc_pdf_res,$(r))))

# --- Which sources a flavour compiles -------------------------------------------
oc_tag  = $(patsubst .%,%,$(suffix $(basename $(notdir $(1)))))
oc_stem = $(dir $(1))$(firstword $(subst ., ,$(notdir $(1))))
oc_best = $(firstword $(filter $(foreach o,$(2),$(if $(filter $(call oc_stem,$(o)),$(call oc_stem,$(1))),$(call oc_tag,$(o)))),$(3)))
#   $(call oc_pick,<sources>,<platforms, first preferred>)
oc_pick = $(foreach s,$(1),$(if $(filter $(PLATFORMS),$(call oc_tag,$(s))),$(if $(filter $(call oc_tag,$(s)),$(call oc_best,$(s),$(1),$(2))),$(s)),$(s)))
# A program's main.c is linked by itself (tools/make/programs.mk), never archived.
oc_lib_src = $(call oc_pick,$(filter-out %/main.c,$(sort $(wildcard libs/$(1)/src/*/*.c))),$(2))

# --- The rules of a flavour --------------------------------------------------------
# A flavour F defines F_DIR (its directory under build/), F_CC (the compiler
# and its flags), F_AR, F_PLAT (its platforms, first preferred), F_DEPS (what
# its objects wait for), F_LIBS_<name> (extra flags of a submodule), F_EXT_<name>
# (of a third-party source),
# F_GEN_SRC_<name> (generated sources in place of GEN_SRC_<name>) and
# F_STAMP (its compiler line, as a file).
#   $(eval $(call oc_flavour,F))
define oc_flavour
$(call oc_stamp,$($(1)_DIR)/.cc,$($(1)_CC))
$(1)_STAMP := $($(1)_DIR)/.cc
$(foreach l,$(LIBS),$(call oc_lib,$(1),$(l)))
$(foreach e,$(EXTERNALS),$(call oc_ext,$(1),$(e)))
endef

#   the archive of submodule $(2) in flavour $(1)
define oc_lib
$(1)_SRC_$(2)  := $$(call oc_lib_src,$(2),$$($(1)_PLAT)) $$(or $$($(1)_GEN_SRC_$(2)),$$(GEN_SRC_$(2)))
$(1)_OBJS_$(2) := $$(patsubst %.c,$$($(1)_DIR)/obj/%.o,$$($(1)_SRC_$(2)))
$(1)_MAIN_$(2) := $$(patsubst %.c,$$($(1)_DIR)/obj/%.o,$$(wildcard libs/$(2)/src/*/main.c))
$$($(1)_DIR)/lib/lib$(2).a: $$($(1)_OBJS_$(2))
	@mkdir -p $$(@D)
	@rm -f $$@
	$$($(1)_AR) rcs $$@ $$^
$$($(1)_OBJS_$(2)) $$($(1)_MAIN_$(2)): $$($(1)_DIR)/obj/%.o: %.c $$($(1)_STAMP) $$(LIB_DEPS_$(2)) | $$($(1)_DEPS) $$($(1)_DEPS_$(2))
	@mkdir -p $$(@D)
	$$($(1)_CC) $$(LIB_FLAGS_$(2)) $$($(1)_LIBS_$(2)) $$(if $$(filter $$<,$$(BUILD_ID_SRC)),$$(BUILD_ID_DEF)) -MMD -MP -c $$< -o $$@
$$(filter $$(patsubst %.c,$$($(1)_DIR)/obj/%.o,$$(BUILD_ID_SRC)),$$($(1)_OBJS_$(2)) $$($(1)_MAIN_$(2))): $$(BUILD_ID_STAMP)
-include $$($(1)_OBJS_$(2):.o=.d) $$($(1)_MAIN_$(2):.o=.d)

endef

#   the archive of third-party source $(2) in flavour $(1), build/<F>/lib/libext_<name>.a
#   (a header-only library is compiled from its header, as C)
define oc_ext
$(1)_OBJS_ext_$(2) := $$(patsubst %,$$($(1)_DIR)/obj/%.o,$$(EXT_SRC_$(2)))
$$($(1)_DIR)/lib/libext_$(2).a: $$($(1)_OBJS_ext_$(2))
	@mkdir -p $$(@D)
	@rm -f $$@
	$$($(1)_AR) rcs $$@ $$^
$$($(1)_OBJS_ext_$(2)): $$($(1)_DIR)/obj/%.o: % $$($(1)_STAMP) $$(EXT_DEPS_$(2)) | $$($(1)_DEPS)
	@mkdir -p $$(@D)
	$$(filter-out -Werror -Wall -Wextra,$$($(1)_CC)) -w $$(EXT_FLAGS_$(2)) $$($(1)_EXT_$(2)) -x c -c $$< -o $$@

endef

#   $(call oc_archives,<flavour>,<submodules and ext_<external>s>)
oc_archives = $(foreach l,$(2),$($(1)_DIR)/lib/lib$(l).a)

# --- The flavours ---------------------------------------------------------------------
COMMON_INC := $(LIB_INC) $(EXT_INC)

# The test seams (the loop driven from a test's thread, a writer with no
# threads, a sign-in without the page): compiled only into the test, nightly,
# ThreadSanitizer and fuzzing builds, never into what ships
# (docs/details/WRITING-TESTS.md §3; make dist checks the daemon).
TEST_SEAMS := -DOC_TEST_SEAMS

# host: the machine's own programs, the daemon and the Linux clients.
host_DIR  := build/host
host_CC   := $(CC) $(CSTD) $(WARN) -O2 $(COMMON_INC) $(HOST_INC) -I$(SDL3_LINUX)/include
host_AR   := $(AR)
host_PLAT := linux native
host_DEPS := $(HOST_DEPS)
# Only the clients' Linux sources need the desktop's packages and SDL3: the
# daemon builds without them.
LINUX_DEPS := $(SDL3_LINUX)/lib/libSDL3.a build/.linux_pkgs
$(foreach l,ocgui ocplat ocav sdltext,$(eval host_LIBS_$(l) = $$(LINUX_PKG_CFLAGS))$(eval host_DEPS_$(l) := $(LINUX_DEPS)))

# test: the test suites, unoptimised for their stacks, but the kits, which the
# suites run over real models.
test_DIR  := build/test
test_GEN_SRC_openchimed := $(TEST_GEN_SRC_openchimed)
test_CC   := $(CC) $(CSTD) $(WARN) $(TEST_SEAMS) -O0 -g $(COMMON_INC) $(HOST_INC) -I$(SDL3_LINUX)/include
test_AR   := $(AR)
test_PLAT := none linux native
test_DEPS := $(HOST_DEPS) $(LINUX_DEPS)
$(foreach l,ocgui ocplat ocav sdltext,$(eval test_LIBS_$(l) = $$(LINUX_PKG_CFLAGS)))
$(foreach l,nnkit ttskit sttkit sumkit pdfkit segkit,$(eval test_LIBS_$(l) := -O2))

# tsan: the test suites under ThreadSanitizer.
tsan_DIR  := build/tsan
tsan_GEN_SRC_openchimed := $(TEST_GEN_SRC_openchimed)
tsan_CC   := $(CC) $(CSTD) $(WARN) $(TEST_SEAMS) -O1 -g -fsanitize=thread $(COMMON_INC) $(HOST_INC) -I$(SDL3_LINUX)/include
tsan_AR   := $(AR)
tsan_PLAT := $(test_PLAT)
tsan_DEPS := $(test_DEPS)
$(foreach l,ocgui ocplat ocav sdltext,$(eval tsan_LIBS_$(l) = $$(LINUX_PKG_CFLAGS)))

# asan: the test suites under AddressSanitizer and UndefinedBehaviorSanitizer.
ASAN_SAN  := -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
asan_DIR  := build/asan
asan_GEN_SRC_openchimed := $(TEST_GEN_SRC_openchimed)
asan_CC   := $(CC) $(CSTD) $(WARN) $(TEST_SEAMS) -O1 -g $(ASAN_SAN) $(COMMON_INC) $(HOST_INC) -I$(SDL3_LINUX)/include
asan_AR   := $(AR)
asan_PLAT := $(test_PLAT)
asan_DEPS := $(test_DEPS)
$(foreach l,ocgui ocplat ocav sdltext,$(eval asan_LIBS_$(l) = $$(LINUX_PKG_CFLAGS)))
# MicroPython finds what is in use, and how deep it is, by its real stack, so
# its variables stay on it and not on AddressSanitizer's stand-in.
asan_LIBS_pykit      := --param asan-use-after-return=0
asan_EXT_micropython := $(asan_LIBS_pykit)

# fuzz: the fuzzing harnesses' code under test, instrumented for coverage,
# AddressSanitizer and UndefinedBehaviorSanitizer.
FUZZ_SAN  := -fsanitize=address,undefined -fno-sanitize-recover=undefined
fuzz_DIR  := build/fuzz
fuzz_GEN_SRC_openchimed := $(TEST_GEN_SRC_openchimed)
fuzz_CC   := $(FUZZ_CC) $(CSTD) $(WARN) $(TEST_SEAMS) -O1 -g -fsanitize=fuzzer-no-link $(FUZZ_SAN) $(COMMON_INC) $(HOST_INC)
fuzz_AR   := $(AR)
fuzz_PLAT := $(test_PLAT)
fuzz_DEPS := $(HOST_DEPS)
fuzz_LIBS_pykit      := -fsanitize-address-use-after-return=never
# It keeps functions of every kind under one type and calls each as its own, and
# adds nothing to a pointer to nothing.
fuzz_EXT_micropython := $(fuzz_LIBS_pykit) -fno-sanitize=function,pointer-overflow

# harness: the daemon and the graphical client exactly as the host builds them,
# with the test harness compiled in (OC_HARNESS: the client's driven mode, the
# daemon's SYNC barrier and held wall clock), for the nightly suite to drive
# (docs/details/TESTING.md, "The nightly suite"). Never shipped: make dist
# checks the release has none of it.
harness_DIR  := build/harness
harness_CC   := $(host_CC) -DOC_HARNESS
harness_AR   := $(AR)
harness_PLAT := $(host_PLAT)
harness_DEPS := $(HOST_DEPS)
$(foreach l,ocgui ocplat ocav sdltext,$(eval harness_LIBS_$(l) = $$(LINUX_PKG_CFLAGS))$(eval harness_DEPS_$(l) := $(LINUX_DEPS)))

$(foreach f,host test tsan asan fuzz harness,$(eval $(call oc_flavour,$(f))))
