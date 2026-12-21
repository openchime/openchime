# What the build makes of external/ and fetches: the toolchains, and the
# vendored libraries, each built pinned by its script in tools/build/ into
# build/deps/ (docs/details/VENDORS.md), once. make clean leaves build/deps/.

# --- Toolchains, fetched pinned on first use ------------------------------------
EMSDK_DIR      := build/deps/emsdk-6.0.13
LLVM_MINGW_DIR := build/deps/llvm-mingw-20261020
EMCC     := $(EMSDK_DIR)/upstream/emscripten/emcc
MINGW_CC := $(LLVM_MINGW_DIR)/bin/x86_64-w64-mingw32-gcc
export PATH := $(CURDIR)/$(LLVM_MINGW_DIR)/bin:$(CURDIR)/$(EMSDK_DIR)/upstream/emscripten:$(CURDIR)/$(EMSDK_DIR)/node-bin:$(PATH)
$(EMCC):
	tools/build/emsdk.sh
	@touch -c $@
$(MINGW_CC):
	tools/build/llvm_mingw.sh
	@touch -c $@
# The web widget's packages, and esbuild, which bundles them.
WIDGET_DEPS := build/deps/widget/.fetched
$(WIDGET_DEPS): tools/build/widget_deps.sha512 tools/build/widget_deps.sh
	tools/build/widget_deps.sh
# The host's clang, for its libFuzzer runtime (the fuzzing harnesses alone).
FUZZ_CC := $(firstword $(wildcard /usr/bin/clang /usr/local/bin/clang) clang)

# --- The vendored libraries, for Linux ------------------------------------------
# $(1) the prefix of the variables, $(2) the directory suffix (-aarch64 for the
# arm64 build, empty for the machine's own), $(3) what the scripts are run with.
define oc_linux_deps
$(1)_MBEDTLS := build/deps/mbedtls-3.6.7$(2)
$(1)_JPEG    := build/deps/libjpeg-turbo-3.2.1$(2)
$(1)_SPNG    := build/deps/libspng-0.7.4$(2)
$(1)_WEBP    := build/deps/libwebp-1.6.0$(2)
$(1)_VPX     := build/deps/libvpx-1.17.0$(2)
$(1)_OPUS    := build/deps/opus-1.6.1$(2)
$(1)_SPEEX   := build/deps/speexdsp-1.2.1$(2)
$(1)_AVC     := build/deps/libavc-1.10.0$(2)
$(1)_LAME    := build/deps/lame-3.100$(2)
$(1)_INC  := $$(foreach d,MBEDTLS JPEG SPNG WEBP VPX OPUS SPEEX AVC LAME,-I$$($(1)_$$(d))/include)
# Link order: mbedTLS tls -> x509 -> crypto; libwebp before sharpyuv.
$(1)_LIBS := $$($(1)_MBEDTLS)/library/libmbedtls.a $$($(1)_MBEDTLS)/library/libmbedx509.a \
             $$($(1)_MBEDTLS)/library/libmbedcrypto.a \
             $$($(1)_WEBP)/lib/libwebp.a $$($(1)_WEBP)/lib/libsharpyuv.a $$($(1)_SPNG)/lib/libspng.a \
             $$($(1)_JPEG)/lib/libjpeg.a $$($(1)_AVC)/lib/libavcenc.a $$($(1)_LAME)/lib/libmp3lame.a \
             $$($(1)_VPX)/lib/libvpx.a $$($(1)_OPUS)/lib/libopus.a $$($(1)_SPEEX)/lib/libspeexdsp.a
# One file each script leaves: what the objects wait for.
$(1)_DEPS := $$($(1)_MBEDTLS)/library/libmbedtls.a $$($(1)_JPEG)/lib/libjpeg.a $$($(1)_SPNG)/lib/libspng.a \
             $$($(1)_WEBP)/lib/libwebp.a $$($(1)_VPX)/lib/libvpx.a $$($(1)_OPUS)/lib/libopus.a \
             $$($(1)_SPEEX)/lib/libspeexdsp.a $$($(1)_AVC)/lib/libavcenc.a $$($(1)_LAME)/lib/libmp3lame.a
$$($(1)_MBEDTLS)/library/libmbedtls.a: ; $(3) tools/build/mbedtls.sh
$$($(1)_JPEG)/lib/libjpeg.a:           ; $(3) tools/build/libjpeg_turbo.sh
$$($(1)_SPNG)/lib/libspng.a:           ; $(3) tools/build/libspng.sh
$$($(1)_WEBP)/lib/libwebp.a:           ; $(3) tools/build/libwebp.sh
$$($(1)_VPX)/lib/libvpx.a:             ; $(3) tools/build/libvpx.sh native
$$($(1)_OPUS)/lib/libopus.a:           ; $(3) tools/build/opus.sh native
$$($(1)_SPEEX)/lib/libspeexdsp.a:      ; $(3) tools/build/speexdsp.sh native
$$($(1)_AVC)/lib/libavcenc.a:          ; $(3) tools/build/libavc.sh
$$($(1)_LAME)/lib/libmp3lame.a:        ; $(3) tools/build/lame.sh
$$(filter-out $$($(1)_DEPS),$$($(1)_LIBS)): $$($(1)_DEPS)
endef
# The machine's own.
$(eval $(call oc_linux_deps,HOST,,))
# arm64, cross-built with Ubuntu's compiler (make dist ARCH=aarch64).
ARM_CC := aarch64-linux-gnu-gcc-12
$(eval $(call oc_linux_deps,ARM,-aarch64,OC_ARCH=aarch64 CC=$(ARM_CC) AR=aarch64-linux-gnu-ar))

# SDL3, natively, for the Linux client.
SDL3_LINUX := build/deps/sdl3-3.4.14
$(SDL3_LINUX)/lib/libSDL3.a:
	tools/build/sdl3_linux.sh

# --- For Windows (llvm-mingw) ------------------------------------------------------
WIN_MBEDTLS := build/deps/mbedtls-3.6.7-win
WIN_VPX     := build/deps/libvpx-1.17.0-win
WIN_OPUS    := build/deps/opus-1.6.1-win
WIN_SPEEX   := build/deps/speexdsp-1.2.1-win
WIN_SDL3    := build/deps/sdl3-3.4.14-win
WIN_INC  := $(foreach d,$(WIN_MBEDTLS) $(WIN_VPX) $(WIN_OPUS) $(WIN_SPEEX) $(WIN_SDL3),-I$(d)/include)
WIN_LIBS := $(WIN_MBEDTLS)/library/libmbedtls.a $(WIN_MBEDTLS)/library/libmbedx509.a $(WIN_MBEDTLS)/library/libmbedcrypto.a \
            $(WIN_VPX)/lib/libvpx.a $(WIN_OPUS)/lib/libopus.a $(WIN_SPEEX)/lib/libspeexdsp.a
WIN_DEPS := $(WIN_MBEDTLS)/library/libmbedtls.a $(WIN_VPX)/lib/libvpx.a $(WIN_OPUS)/lib/libopus.a \
            $(WIN_SPEEX)/lib/libspeexdsp.a $(WIN_SDL3)/lib/libSDL3.a
$(WIN_MBEDTLS)/library/libmbedtls.a: | $(MINGW_CC) ; tools/build/mbedtls_windows.sh
$(WIN_VPX)/lib/libvpx.a:             | $(MINGW_CC) ; tools/build/libvpx.sh windows
$(WIN_OPUS)/lib/libopus.a:           | $(MINGW_CC) ; tools/build/opus.sh windows
$(WIN_SPEEX)/lib/libspeexdsp.a:      | $(MINGW_CC) ; tools/build/speexdsp.sh windows
$(WIN_SDL3)/lib/libSDL3.a:           | $(MINGW_CC) ; tools/build/sdl3_windows.sh
$(filter-out $(WIN_DEPS),$(WIN_LIBS)): $(WIN_DEPS)

# --- For the browser (Emscripten) ----------------------------------------------------
WEB_DEPS_DIR := build/deps/wasm
WEB_INC  := $(foreach d,mbedtls sdl3 libvpx opus speexdsp,-I$(WEB_DEPS_DIR)/$(d)/include)
WEB_LIBS := $(WEB_DEPS_DIR)/mbedtls/library/libmbedtls.a $(WEB_DEPS_DIR)/mbedtls/library/libmbedx509.a \
            $(WEB_DEPS_DIR)/mbedtls/library/libmbedcrypto.a $(WEB_DEPS_DIR)/sdl3/lib/libSDL3.a \
            $(WEB_DEPS_DIR)/libvpx/lib/libvpx.a $(WEB_DEPS_DIR)/opus/lib/libopus.a $(WEB_DEPS_DIR)/speexdsp/lib/libspeexdsp.a
WEB_DEPS := $(WEB_DEPS_DIR)/mbedtls/library/libmbedtls.a $(WEB_DEPS_DIR)/sdl3/lib/libSDL3.a $(WEB_DEPS_DIR)/libvpx/lib/libvpx.a
$(WEB_DEPS_DIR)/mbedtls/library/libmbedtls.a: | $(EMCC) ; tools/build/mbedtls_wasm.sh
$(WEB_DEPS_DIR)/sdl3/lib/libSDL3.a:           | $(EMCC) ; tools/build/sdl3_wasm.sh
$(WEB_DEPS_DIR)/libvpx/lib/libvpx.a:          | $(EMCC) ; tools/build/media_wasm.sh
$(filter-out $(WEB_DEPS),$(WEB_LIBS)): $(WEB_DEPS)

# --- Third-party sources compiled with ours -------------------------------------------
# Each is compiled as released, with its warnings off (-w): it is not our code
# to change. SQLite with FTS5, which migrate.c's messages_fts needs, and
# without what the daemon provably does not use; Argon2 with one lane.
EXT_SRC_sqlite    := external/sqlite/sqlite3.c
EXT_SRC_argon2    := $(addprefix external/argon2/,argon2.c core.c encoding.c ref.c thread.c blake2/blake2b.c)
EXT_SRC_utf8proc  := external/utf8proc/utf8proc.c
EXT_SRC_picohttp  := external/picohttpparser/picohttpparser.c
EXT_SRC_qrcodegen := external/qrcodegen/qrcodegen.c
EXT_SRC_fvad      := $(wildcard external/libfvad/src/*.c external/libfvad/src/*/*.c)
EXT_SRC_jsmn      := external/jsmn/jsmn.h
EXT_SRC_termbox2  := external/termbox2/termbox2.h
EXT_SRC_miniaudio := external/miniaudio/miniaudio.h
EXT_SRC_stbiw     := external/stb/stb_image_write.h
# quickjs-ng's engine alone: quickjs-libc, its file, process and socket
# modules, is not vendored and never linked (APPS.md §10.2).
EXT_SRC_quickjs   := $(addprefix external/quickjs-ng/,quickjs.c libregexp.c libunicode.c dtoa.c)
# WAMR's interpreter alone (APPS.md §10.2): the fast interpreter, its loader, the
# thread manager a stop needs, the memory allocator and the Linux platform layer.
# No AOT, JIT, WASI or libc of its own is vendored, and no assembly: the
# daemon's imports are WAMR's "raw" natives, called from C with an array of
# arguments, so no per-CPU call trampoline is needed and the pure-C one WAMR
# ships stands in for it. No target is named, so nothing CPU-specific is
# compiled (and WAMR's one inline instruction, wrgsbase, is switched off).
WAMR_CORE := external/wamr/core
EXT_SRC_wamr      := $(addprefix $(WAMR_CORE)/iwasm/common/,wasm_runtime_common.c wasm_exec_env.c wasm_memory.c \
                       wasm_native.c wasm_loader_common.c wasm_blocking_op.c wasm_application.c wasm_shared_memory.c \
                       wasm_c_api.c arch/invokeNative_general.c) \
                     $(addprefix $(WAMR_CORE)/iwasm/interpreter/,wasm_loader.c wasm_runtime.c wasm_interp_fast.c) \
                     $(WAMR_CORE)/iwasm/libraries/thread-mgr/thread_manager.c \
                     $(wildcard $(WAMR_CORE)/shared/utils/*.c) $(WAMR_CORE)/shared/mem-alloc/mem_alloc.c \
                     $(wildcard $(WAMR_CORE)/shared/mem-alloc/ems/*.c) $(WAMR_CORE)/shared/platform/linux/platform_init.c \
                     $(addprefix $(WAMR_CORE)/shared/platform/common/posix/,posix_malloc.c posix_thread.c posix_time.c \
                       posix_memmap.c posix_sleep.c posix_blocking_op.c)
EXT_FLAGS_sqlite  := -DSQLITE_ENABLE_FTS5 -DSQLITE_THREADSAFE=1 -DHAVE_USLEEP=1 -DSQLITE_OMIT_LOAD_EXTENSION \
                     -DSQLITE_OMIT_DEPRECATED -DSQLITE_DQS=0 -DSQLITE_DEFAULT_MEMSTATUS=0 \
                     -DSQLITE_LIKE_DOESNT_MATCH_BLOBS -DSQLITE_OMIT_SHARED_CACHE
EXT_FLAGS_argon2  := -DARGON2_NO_THREADS -Iexternal/argon2
EXT_FLAGS_fvad    := -Iexternal/libfvad/include
EXT_FLAGS_termbox2  := -DTB_IMPL
EXT_FLAGS_miniaudio := -DMINIAUDIO_IMPLEMENTATION -DMA_NO_DECODING -DMA_NO_ENCODING -DMA_NO_GENERATION \
                       -DMA_NO_RESOURCE_MANAGER -DMA_NO_NODE_GRAPH -DMA_NO_ENGINE
EXT_FLAGS_stbiw     := -DSTB_IMAGE_WRITE_IMPLEMENTATION -DSTBI_WRITE_NO_STDIO
EXT_FLAGS_quickjs   := -D_GNU_SOURCE -Iexternal/quickjs-ng
# What WAMR is built with. The thread manager is on because without it a loop
# that makes no calls never sees a request to stop. Linear memory and every other
# allocation go through the runtime's allocator (WITH_USAGE), so an app's memory
# is all counted. Bounds are checked in software: no signal handlers, no 8 GB maps.
WAMR_DEFS := -DBH_PLATFORM_LINUX -DBH_MALLOC=wasm_runtime_malloc -DBH_FREE=wasm_runtime_free -DWASM_HAVE_MREMAP=1 \
             -DWASM_ENABLE_INTERP=1 -DWASM_ENABLE_FAST_INTERP=1 -DWASM_ENABLE_AOT=0 -DWASM_ENABLE_JIT=0 \
             -DWASM_ENABLE_FAST_JIT=0 -DWASM_ENABLE_LIBC_BUILTIN=0 -DWASM_ENABLE_LIBC_WASI=0 -DWASM_ENABLE_THREAD_MGR=1 \
             -DWASM_ENABLE_SHARED_MEMORY=0 -DWASM_ENABLE_BULK_MEMORY=1 -DWASM_ENABLE_BULK_MEMORY_OPT=0 -DWASM_ENABLE_SIMD=0 \
             -DWASM_ENABLE_REF_TYPES=0 -DWASM_ENABLE_GC=0 -DWASM_ENABLE_EXCE_HANDLING=0 -DWASM_ENABLE_MEMORY64=0 \
             -DWASM_ENABLE_MULTI_MEMORY=0 -DWASM_ENABLE_EXTENDED_CONST_EXPR=0 -DWASM_ENABLE_TAIL_CALL=0 \
             -DWASM_ENABLE_MULTI_MODULE=0 -DWASM_ENABLE_MINI_LOADER=0 -DWASM_ENABLE_LIB_PTHREAD=0 \
             -DWASM_ENABLE_LIB_WASI_THREADS=0 -DWASM_ENABLE_LOAD_CUSTOM_SECTION=0 -DWASM_ENABLE_DUMP_CALL_STACK=0 \
             -DWASM_ENABLE_APP_FRAMEWORK=0 -DWASM_ENABLE_SPEC_TEST=0 -DWASM_ENABLE_DEBUG_INTERP=0 \
             -DWASM_DISABLE_HW_BOUND_CHECK=1 -DWASM_DISABLE_STACK_HW_BOUND_CHECK=1 -DWASM_MEM_ALLOC_WITH_USAGE=1 \
             -DWASM_DISABLE_WRITE_GS_BASE=1
# Two of UndefinedBehaviorSanitizer's checks are off for WAMR's files, for what
# WAMR does by design and no CPU it runs on minds: its loader writes compiled
# code at any address (alignment), and it adds a zero offset to the null data
# of a memory with no pages (pointer-overflow). AddressSanitizer, which sees any
# read or write out of bounds, and every other check stay on.
EXT_FLAGS_wamr      := -std=gnu11 -fno-sanitize=alignment,pointer-overflow -D_GNU_SOURCE $(WAMR_DEFS) $(addprefix -I$(WAMR_CORE)/,iwasm/include iwasm/common iwasm/interpreter \
                       iwasm/libraries/thread-mgr shared/utils shared/mem-alloc shared/platform/linux shared/platform/include .)
# MicroPython, the interpreter in-workspace apps in Python run on (APPS.md §10.2):
# its language and the few modules without an operating system in them, by
# libs/pykit's configuration (libs/pykit/src/pyk/mpconfigport.h). pykit.priv.h goes
# before each source, so that the state MicroPython keeps in one global is the
# running app's; mpstate.c, which would define that global, is left out. Each
# function calls pykit as it starts (-finstrument-functions), which is what
# bounds the stack where MicroPython does not look at it.
MPY := external/micropython
MPY_GEN := build/gen/micropython
MPY_HDRS := $(addprefix $(MPY_GEN)/genhdr/,qstrdefs.generated.h moduledefs.h root_pointers.h mpversion.h)
EXT_SRC_micropython := $(filter-out $(MPY)/py/mpstate.c,$(wildcard $(MPY)/py/*.c)) \
                       $(addprefix $(MPY)/extmod/,modjson.c modre.c modbinascii.c modhashlib.c)
MPY_INC := -Ilibs/pykit/src/pyk -I$(MPY) -I$(MPY)/ports/embed -I$(MPY_GEN)
EXT_FLAGS_micropython := -std=gnu11 -finstrument-functions -Ilibs/pykit/src $(MPY_INC) -include pyk/pykit.priv.h
EXT_DEPS_micropython := $(MPY_HDRS) $(wildcard libs/pykit/src/pyk/*.h)
# Its version is the release's, not this repository's, and its date the release's.
$(MPY_HDRS) &: $(wildcard $(MPY)/py/* $(MPY)/extmod/*) libs/pykit/src/pyk/mpconfigport.h libs/pykit/src/pyk/pykit.priv.h tools/make/micropython.mk
	@mkdir -p $(MPY_GEN)
	+MICROPY_GIT_TAG=v1.29.0 MICROPY_GIT_HASH=release SOURCE_DATE_EPOCH=1787529600 \
	    $(MAKE) --no-print-directory -f tools/make/micropython.mk BUILD=$(MPY_GEN) all
	@touch $(MPY_HDRS)
EXTERNALS := sqlite argon2 utf8proc picohttp qrcodegen fvad jsmn termbox2 miniaudio stbiw quickjs wamr micropython
# The include directories of the header-only and compiled-in ones.
EXT_INC := $(addprefix -Iexternal/,jsmn utf8proc picohttpparser qrcodegen termbox2 stb miniaudio argon2 sqlite libfvad/include miniz quickjs-ng)
