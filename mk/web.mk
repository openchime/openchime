# The browser client (docs/details/WEB.md): the same application layer as Windows
# (client/gui/app) over the browser platform (client/gui/platform/web), the
# canvas text backend, the core, and stand-ins for what a browser lacks.
# Emscripten is fetched pinned on first use (mk/toolchains.mk); mbedTLS, SDL3
# and the codecs for wasm are built once, under third_party/wasm/ beside the
# native ones, so `make clean` keeps them as it keeps the Windows libraries
# (scripts/build/*_wasm.sh), with the toolchain's directory on their PATH; a
# change to a script, its pinned version among it, builds that library again.
#
# `make build/web/openchime.js` builds it. WEB=1 (Makefile, "Features") also compiles its loader
# into the daemon, which then serves the client at /app/.
WEB_DIR     := build/web
WEB_MBEDTLS := third_party/wasm/mbedtls/library
WEB_SDL3    := third_party/wasm/sdl3
WEB_CFLAGS  := -std=gnu11 -D_GNU_SOURCE -O2 $(WARN_CFLAGS) -pthread

$(WEB_MBEDTLS)/libmbedtls.a: $(EMCC) scripts/build/mbedtls_wasm.sh
	@echo "openchime: building mbedTLS for wasm (about a minute, once)"
	rm -rf third_party/wasm/mbedtls
	scripts/build/mbedtls_wasm.sh
	@touch -c $@
$(WEB_SDL3)/lib/libSDL3.a: $(EMCC) scripts/build/sdl3_wasm.sh
	@echo "openchime: building SDL3 for wasm (a few minutes, once)"
	rm -rf third_party/wasm/sdl3 third_party/wasm/sdl3-src
	scripts/build/sdl3_wasm.sh
	@touch -c $@
# Media in the browser: the portable media, voice and call code as the desktop
# links it, over the browser's capture and audio backends in place of Media
# Foundation, Graphics Capture and miniaudio; the codecs built for wasm.
WEB_MEDIA_LIBS := third_party/wasm/libvpx/lib/libvpx.a third_party/wasm/opus/lib/libopus.a third_party/wasm/speexdsp/lib/libspeexdsp.a
$(WEB_MEDIA_LIBS) &: $(EMCC) scripts/build/media_wasm.sh
	@echo "openchime: building libvpx, opus and speexdsp for wasm (a few minutes, once)"
	rm -rf third_party/wasm/libvpx third_party/wasm/opus third_party/wasm/speexdsp
	scripts/build/media_wasm.sh
	@touch -c $(WEB_MEDIA_LIBS)

# The client. Asyncify lets its own loop yield to the page.
WEB_MEDIA_SRC := $(filter-out client/core/media/audio_ma.c client/core/media/cap_mf.c client/core/media/cap_wgc.c,$(MEDIA_SRC)) \
                 $(VOICE_SRC) $(CALL_SRC) client/gui/platform/web/cap_web.c client/gui/platform/web/audio_web.c \
                 client/gui/platform/web/devices_web.c
# Extra link flags for a one-off build (`make build/web/openchime.js WEB_LDEXTRA=--profiling-funcs`
# keeps the function names a browser's debugger shows in a wasm stack).
WEB_LDEXTRA ?=
WEB_GUI_SRC := $(APP_GUI_SRC) client/gui/platform/web/plat_web.c client/gui/platform/web/a11y_web.c \
               client/gui/platform/web/secret_mem.c client/shared/icons.c client/shared/feedback.c \
               client/shared/osnotify_web.c sdltext/st_canvas.c $(SDLTEXT_COMMON) $(GFX_SRC) \
               $(WEB_MEDIA_SRC)
WEB_GUI_INC := -Ishared -Iclient/core -Iclient/core/media -Iclient/core/voice -Iclient/core/call \
               -Iclient/gui/app -Iclient/gui/platform -Iclient/shared -Isdltext -Iclient/gui/gfx -Ithird_party/jsmn \
               -I$(WEB_SDL3)/include -Ithird_party/wasm/mbedtls/include \
               -Ithird_party/wasm/libvpx/include -Ithird_party/wasm/opus/include -Ithird_party/wasm/speexdsp/include -Ithird_party/libfvad/include
WEB_GUI_CFLAGS := -std=gnu11 -D_GNU_SOURCE -O2 $(WARN_CFLAGS) -pthread -Wno-typedef-redefinition
WEB_GUI_OBJS := $(call oc_objs,build/wasm/gui,$(WEB_GUI_SRC))
# The application says its build (About OpenChime): compiled with the id, and
# again when the id changes.
build/wasm/gui/client/gui/app/app.o: WEB_GUI_CFLAGS += $(VERSION_DEF)
build/wasm/gui/client/gui/app/app.o: $(BUILD_ID_STAMP)
# The browser has no loopback listener for a sign-in's return: the core's
# signin.c is replaced by signin_web.c, the same API over the page (WEB.md).
WEB_CORE_SRC  := $(filter-out client/core/signin.c,$(CORE_SRC)) client/core/signin_web.c
WEB_CORE_OBJS := $(call oc_objs,build/wasm/core,$(WEB_CORE_SRC) $(SHARED_SRC))
# Two trees, the GUI's flags and the core's, each object writing its header
# dependencies beside it (oc_obj_rules, mk/sources.mk): a header edit
# recompiles every web object that includes it, and only those. A new compiler
# recompiles everything; the wasm libraries need only exist first.
WEB_GUI_CC  = $(EMCC) $(WEB_GUI_CFLAGS) $(WEB_GUI_INC)
WEB_CORE_CC = $(EMCC) $(WEB_CFLAGS) -Ishared $(CORE_INC) -Iclient/shared -Ithird_party/jsmn -Ithird_party/wasm/mbedtls/include
# The libraries are prerequisites, not only built first: they stay across
# `make clean`, so one rebuilt (its script changed) brings new headers, and every
# object compiled against the old ones is compiled again.
$(eval $(call oc_obj_rules,build/wasm/gui,WEB_GUI_CC,$(EMCC) $(WEB_SDL3)/lib/libSDL3.a $(WEB_MBEDTLS)/libmbedtls.a $(WEB_MEDIA_LIBS),))
$(eval $(call oc_obj_rules,build/wasm/core,WEB_CORE_CC,$(EMCC) $(WEB_MBEDTLS)/libmbedtls.a,))
-include $(WEB_GUI_OBJS:.o=.d) $(WEB_CORE_OBJS:.o=.d)
# WEB_PREBUILT: a directory holding a web client already built for this build
# id (build/web from another job, with its .build_id), taken as it is: no
# Emscripten, no compile, no link. The release-candidate's stage takes the
# test job's this way, so the client is built once (docs/details/CONTRIBUTING.md,
# "Billed minutes"); one built for another id is refused.
WEB_PREBUILT ?=
ifneq ($(WEB_PREBUILT),)
$(WEB_DIR)/openchime.js: $(WEB_PREBUILT)/openchime.js
	@[ "$$(cat $(WEB_PREBUILT)/.build_id 2>/dev/null)" = "$(OC_BUILD_ID)" ] || \
	    { echo "web: $(WEB_PREBUILT) was built for build '$$(cat $(WEB_PREBUILT)/.build_id 2>/dev/null)', not '$(OC_BUILD_ID)'" >&2; exit 1; }
	mkdir -p $(WEB_DIR) web
	cp -r $(WEB_PREBUILT)/. $(WEB_DIR)/
	cp $(WEB_DIR)/openchime.wasm web/
	gzip -9 -n -c web/openchime.wasm > web/openchime.wasm.gz
else
$(WEB_DIR)/openchime.js: $(WEB_GUI_OBJS) $(WEB_CORE_OBJS) client/gui/platform/web/openchime.html $(EMCC)
	mkdir -p $(WEB_DIR)
	$(EMCC) $(WEB_GUI_OBJS) $(WEB_CORE_OBJS) $(WEB_MBEDTLS)/libmbedtls.a $(WEB_MBEDTLS)/libmbedx509.a $(WEB_MBEDTLS)/libmbedcrypto.a $(WEB_SDL3)/lib/libSDL3.a \
	    $(WEB_MEDIA_LIBS) \
	    -pthread -sPTHREAD_POOL_SIZE=16 -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=128MB -sSTACK_SIZE=1MB -sASYNCIFY -sASYNCIFY_STACK_SIZE=65536 \
	    -sAUDIO_WORKLET -sWASM_WORKERS -sDEFAULT_LIBRARY_FUNCS_TO_INCLUDE='$$emscriptenGetAudioObject' \
	    -sENVIRONMENT=web,worker -sWEBSOCKET_SUBPROTOCOL=binary -sEXIT_RUNTIME=0 -sEXPORTED_RUNTIME_METHODS=ccall,cwrap,UTF8ToString,UTF16ToString,stringToNewUTF8,stringToUTF8,FS,ENV \
	    -sFORCE_FILESYSTEM -Wno-pthreads-mem-growth -Wno-limited-postlink-optimizations -O2 $(WEB_LDEXTRA) -o $@
	cp client/gui/platform/web/openchime.html $(WEB_DIR)/openchime.html
	# The daemon serves the wasm from web/ beside its binary (daemon/webapp.h),
	# as it finds its voice data: placed there for a developer's daemon, and
	# copied into the packages the same way by the release. Its gzip copy
	# goes beside it (-n: no name or time, the same bytes every build), which
	# the daemon sends to a browser that takes gzip.
	mkdir -p web
	cp $(WEB_DIR)/openchime.wasm web/
	gzip -9 -n -c web/openchime.wasm > web/openchime.wasm.gz
endif
web: $(WEB_DIR)/openchime.js

# The page and the loader as C arrays for the daemon (daemon/webapp.h). The
# page comes straight from the source and needs no Emscripten; the loader is
# the built one when WEB=1 and empty otherwise, so the daemon still links and
# reports that it has no client. Rebuilt when the switch changes ($(FEATURES_STAMP)).
ifeq ($(WEB),1)
WEBAPP_JS := $(WEB_DIR)/openchime.js
else
WEBAPP_JS :=
endif
$(WEBAPP_RES): client/gui/platform/web/openchime.html $(WEBAPP_JS) scripts/build/embed_res.py $(FEATURES_STAMP)
	mkdir -p $(dir $@)
	python3 scripts/build/embed_res.py $@ oc_webapp_html=client/gui/platform/web/openchime.html oc_webapp_js=$(WEBAPP_JS) \
	    oc_webapp_js_gz=$(if $(WEBAPP_JS),gzip:$(WEBAPP_JS))

