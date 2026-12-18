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
EXTERNALS := sqlite argon2 utf8proc picohttp qrcodegen fvad jsmn termbox2 miniaudio stbiw quickjs
# The include directories of the header-only and compiled-in ones.
EXT_INC := $(addprefix -Iexternal/,jsmn utf8proc picohttpparser qrcodegen termbox2 stb miniaudio argon2 sqlite libfvad/include miniz quickjs-ng)
