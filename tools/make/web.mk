# The web client (WEB.md): the graphical client for the browser, compiled with
# Emscripten into build/web/ (the page, the loader, the module and the
# module gzipped), which the daemon serves beside it and compiles in.

web_DIR  := build/wasm
web_CC   := $(EMCC) $(subst -std=c11,-std=gnu11,$(CSTD)) $(WARN) -O2 -pthread -Wno-typedef-redefinition $(COMMON_INC) $(WEB_INC)
web_AR   := $(EMSDK_DIR)/upstream/emscripten/emar
web_PLAT := web
web_DEPS := $(EMCC) $(WEB_DEPS)
$(eval $(call oc_flavour,web))

WEB_JS   := build/web/openchime.js
WEB_LINK := ocgui ocplat sdltext ocapp ocav occall segkit nnkit ocvoice ocmedia occrypt ocnet octext ocwire ocsys \
            ext_utf8proc ext_fvad ext_jsmn ext_stbiw
WEB_MAIN := $(web_DIR)/obj/libs/ocgui/src/ocg/main.o
$(WEB_JS): $(WEB_MAIN) $(call oc_archives,web,$(WEB_LINK)) $(WEB_LIBS) libs/ocgui/data/openchime.html
	@mkdir -p $(@D)
	$(EMCC) -O2 -pthread $(WEB_MAIN) $(call oc_archives,web,$(WEB_LINK)) $(WEB_LIBS) \
	    -sPTHREAD_POOL_SIZE=16 -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=128MB -sSTACK_SIZE=1MB -sASYNCIFY -sASYNCIFY_STACK_SIZE=65536 \
	    -sAUDIO_WORKLET -sWASM_WORKERS -sDEFAULT_LIBRARY_FUNCS_TO_INCLUDE='$$emscriptenGetAudioObject' \
	    -sENVIRONMENT=web,worker -sWEBSOCKET_SUBPROTOCOL=binary -sEXIT_RUNTIME=0 \
	    -sEXPORTED_RUNTIME_METHODS=ccall,cwrap,UTF8ToString,UTF16ToString,stringToNewUTF8,stringToUTF8,FS,ENV \
	    -sFORCE_FILESYSTEM -Wno-pthreads-mem-growth -Wno-limited-postlink-optimizations -o $@
	cp libs/ocgui/data/openchime.html $(@D)/openchime.html
	gzip -9 -n -c $(@D)/openchime.wasm > $(@D)/openchime.wasm.gz

build-web: $(WEB_JS)
