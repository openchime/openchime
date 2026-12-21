# The programs, each a submodule's main.c over the archives it needs:
# build/openchimed (the daemon), build/openchime-tui (the terminal client) and
# build/openchime-gui (the graphical client), with the daemon's data beside it
# in build/tts/, build/stt/ and build/web/.

# --- The daemon's generated sources ------------------------------------------------
# The web client's page and loader, the common-password list and the font a
# call's recording names people in, compiled in. Each is made again when the
# rule that names its symbols changes.
$(GEN)/webapp_res.c $(GEN)/pw_common.c $(GEN)/callrec_font.c: tools/make/programs.mk
$(GEN)/webapp_res.c: libs/ocgui/data/openchime.html $(WEB_JS) tools/build/embed_res.sh
	@mkdir -p $(@D)
	tools/build/embed_res.sh $@ ocd_webapp_html=libs/ocgui/data/openchime.html ocd_webapp_js=$(WEB_JS) \
	    ocd_webapp_js_gz=gzip:$(WEB_JS)
# The test builds' copy (tools/make/libs.mk): the same page, and a one-line
# stand-in for the loader.
$(GEN)/webapp_res_test.c: libs/ocgui/data/openchime.html tools/build/embed_res.sh tools/make/programs.mk
	@mkdir -p $(@D)
	printf '/* the test builds stand in for the web client loader */\n' > $(GEN)/webapp_stub.js
	tools/build/embed_res.sh $@ ocd_webapp_html=libs/ocgui/data/openchime.html ocd_webapp_js=$(GEN)/webapp_stub.js \
	    ocd_webapp_js_gz=gzip:$(GEN)/webapp_stub.js
# The web widget a website embeds (docs/details/WEB-WIDGET.md), each file but its
# licences gzipped too; and a test build's, each a line.
WIDGET := build/widget
$(WIDGET)/licenses.txt: $(WIDGET_DEPS) $(wildcard libs/openchimed/data/widget/*) tools/build/widget.sh
	tools/build/widget.sh $(WIDGET)
#   $(call oc_widget_res,<directory>): the resources from the files there
oc_widget_res = $(foreach f,widget.js=ocd_widget_js panel.js=ocd_widget_panel_js panel.css=ocd_widget_panel_css,\
    $(word 2,$(subst =, ,$(f)))=$(1)/$(word 1,$(subst =, ,$(f))) $(word 2,$(subst =, ,$(f)))_gz=gzip:$(1)/$(word 1,$(subst =, ,$(f)))) \
    ocd_widget_licenses=$(1)/licenses.txt
$(GEN)/widget_res.c: $(WIDGET)/licenses.txt tools/build/embed_res.sh tools/make/programs.mk
	@mkdir -p $(@D)
	tools/build/embed_res.sh $@ $(call oc_widget_res,$(WIDGET))
$(GEN)/widget_res_test.c: tools/build/embed_res.sh tools/make/programs.mk
	@mkdir -p $(GEN)/widget_stub
	for f in widget.js panel.js panel.css licenses.txt; do echo "/* the test builds stand in for $$f */" > $(GEN)/widget_stub/$$f; done
	tools/build/embed_res.sh $@ $(call oc_widget_res,$(GEN)/widget_stub)
# The common passwords a new one may not be (AUTH.md §2): of SecLists' list as
# published, those of 15 to 128 printable characters, lowercased, each once;
# a shorter one is refused by its length already.
PW_LIST := external/pwlist/xato-net-10-million-passwords-1000000.txt
$(GEN)/pw_common.txt: $(PW_LIST) tools/make/programs.mk
	@mkdir -p $(@D)
	tr -d '\r' < $< | LC_ALL=C awk 'length($$0) >= 15 && length($$0) <= 128 && $$0 ~ /^[[:print:]]+$$/' \
	    | tr 'A-Z' 'a-z' | LC_ALL=C sort -u > $@
$(GEN)/pw_common.c: $(GEN)/pw_common.txt tools/build/pw_common.sh
	@mkdir -p $(@D)
	tools/build/pw_common.sh $@ $<
# The EFF large wordlist, the client core's safety words (PRIVATE-DM.md §5).
$(GEN)/eff_words.c: external/eff-wordlist/eff_large_wordlist.txt tools/build/eff_words.sh tools/make/programs.mk
	@mkdir -p $(@D)
	tools/build/eff_words.sh $@ $<
# The help articles the graphical client shows (libs/ocgui/src/ocg/help.h).
$(GEN)/help_table.c: $(wildcard libs/ocgui/data/help/*.md) tools/build/help_table.sh tools/make/programs.mk
	@mkdir -p $(@D)
	tools/build/help_table.sh $@ libs/ocgui/data/help
$(GEN)/callrec_font.c: external/fonts/NotoSans-Regular.ttf tools/build/embed_res.sh
	@mkdir -p $(@D)
	tools/build/embed_res.sh $@ ocd_callrec_font=external/fonts/NotoSans-Regular.ttf

# --- What each program links ----------------------------------------------------------
# In order, each before what it uses.
DAEMON_LINK := openchimed ttskit sttkit sumkit pdfkit nnkit wasmkit pykit occall ocmedia occrypt ocnet octext ocwire ocsys \
               ext_sqlite ext_argon2 ext_utf8proc ext_picohttp ext_qrcodegen ext_jsmn ext_quickjs ext_wamr \
               ext_micropython
TUI_LINK    := octui tuikit ocplat ocapp ocav occall segkit nnkit ocvoice occrypt ocnet octext ocwire ocsys ocmedia \
               ext_utf8proc ext_fvad ext_qrcodegen ext_jsmn ext_termbox2 ext_miniaudio
GUI_LINK    := ocgui ocplat sdltext ocapp ocav occall segkit nnkit ocvoice ocmedia occrypt ocnet octext ocwire ocsys \
               ext_utf8proc ext_fvad ext_jsmn ext_miniaudio ext_stbiw
LINUX_SYS   := -lresolv -lpthread -ldl -lm

#   $(call oc_main,<flavour>,<submodule>,<namespace>): a program's main.c, compiled
oc_main = $($(1)_DIR)/obj/libs/$(2)/src/$(3)/main.o
#   $(eval $(call oc_link_rule,<program>,<flavour>,<submodule>,<namespace>,<archives>,<what else it waits for>,<link flags>))
define oc_link_rule
$(1): $$(call oc_main,$(2),$(3),$(4)) $$(call oc_archives,$(2),$(5)) $(6)
	@mkdir -p $$(@D)
	$$($(2)_CC) $$(call oc_main,$(2),$(3),$(4)) -Wl,--start-group $$(call oc_archives,$(2),$(5)) -Wl,--end-group $(7) -o $$@
endef

$(eval $(call oc_link_rule,build/openchimed,host,openchimed,ocd,$(DAEMON_LINK),$(HOST_LIBS),$(HOST_LIBS) $(LINUX_SYS)))
$(eval $(call oc_link_rule,build/openchime-tui,host,octui,ocui,$(TUI_LINK),$(HOST_LIBS),$(HOST_LIBS) $$(LINUX_PKG_LIBS) $(LINUX_SYS)))
$(eval $(call oc_link_rule,build/openchime-gui,host,ocgui,ocg,$(GUI_LINK),$(HOST_LIBS) $(SDL3_LINUX)/lib/libSDL3.a,$(HOST_LIBS) $(SDL3_LINUX)/lib/libSDL3.a $$(LINUX_PKG_LIBS) $(LINUX_SYS)))
# The harness copies (tools/make/libs.mk, the harness flavour): the same
# programs with the test harness in, which the nightly suite drives.
$(eval $(call oc_link_rule,build/harness/openchimed,harness,openchimed,ocd,$(DAEMON_LINK),$(HOST_LIBS),$(HOST_LIBS) $(LINUX_SYS)))
$(eval $(call oc_link_rule,build/harness/openchime-gui,harness,ocgui,ocg,$(GUI_LINK),$(HOST_LIBS) $(SDL3_LINUX)/lib/libSDL3.a,$(HOST_LIBS) $(SDL3_LINUX)/lib/libSDL3.a $$(LINUX_PKG_LIBS) $(LINUX_SYS)))

# --- The daemon's data -------------------------------------------------------------------
# Read-aloud's voice and pronunciation data and voice input's recognizer,
# beside the daemon, with the manifest the daemon writes of them. Compiled
# models are never removed (make clean leaves build/tts/ and build/stt/).
TTS_DATA := libs/ttskit/data/voice.bin libs/ttskit/data/voice_license libs/ttskit/data/en-US/lexicon.bin libs/ttskit/data/en-US/guesses.bin
STT_DATA := libs/sttkit/data/recognizer.bin libs/sttkit/data/recognizer_license
build/tts/manifest: build/openchimed $(TTS_DATA)
	mkdir -p build/tts/en-US
	cp libs/ttskit/data/voice.bin libs/ttskit/data/voice_license build/tts/
	cp libs/ttskit/data/en-US/lexicon.bin libs/ttskit/data/en-US/guesses.bin build/tts/en-US/
	build/openchimed --tts-manifest build/tts
build/stt/manifest: build/openchimed $(STT_DATA)
	mkdir -p build/stt
	cp $(STT_DATA) build/stt/
	build/openchimed --stt-manifest build/stt

# Noto Sans CJK, for PDFs' pages (docs/details/IMAGE-PREVIEWS.md §3), with its licence.
build/pdf/noto_sans_cjk_jp.otf: libs/pdfkit/data/noto_sans_cjk_jp.otf libs/pdfkit/data/noto_sans_cjk_jp_license
	mkdir -p build/pdf
	cp $^ build/pdf/

# --- The parts, and the build --------------------------------------------------------------
build-daemon: build/openchimed build/tts/manifest build/stt/manifest build/pdf/noto_sans_cjk_jp.otf
build-tui: build/openchime-tui build/openchime-tui.exe
build-gui: build/openchime-gui build/openchime.exe
build: build-daemon build-tui build-gui build-web build/harness/openchimed build/harness/openchime-gui
	@tools/build/tested_tree.sh record built

# --- The manual harnesses' programs ------------------------------------------------------
# tools/manual/<name>.c, run by hand (docs/details/TESTING.md §5, §6), built as
# build/manual/<name> by `make build/manual/<name>`, over the daemon's archives.
build/manual/%: tools/manual/%.c $(call oc_archives,host,$(DAEMON_LINK)) $(HOST_LIBS)
	@mkdir -p $(@D)
	$(CC) $(CSTD) $(WARN) -O2 -g $(COMMON_INC) $(HOST_INC) $< -Wl,--start-group $(call oc_archives,host,$(DAEMON_LINK)) \
	    -Wl,--end-group $(HOST_LIBS) $(LINUX_SYS) -o $@

# call_load plays call participants as the clients do (TESTING.md §5): the client
# core and the media engine, not the daemon.
CALL_LOAD_LINK := ocplat ocapp ocav occall segkit nnkit ocvoice ocmedia occrypt ocnet octext ocwire ocsys \
                  ext_utf8proc ext_fvad ext_jsmn ext_miniaudio
build/manual/call_load: tools/manual/call_load.c $(call oc_archives,host,$(CALL_LOAD_LINK)) $(HOST_LIBS)
	@mkdir -p $(@D)
	$(CC) $(CSTD) $(WARN) -O2 -g $(COMMON_INC) $(HOST_INC) $< -Wl,--start-group $(call oc_archives,host,$(CALL_LOAD_LINK)) \
	    -Wl,--end-group $(HOST_LIBS) $(LINUX_PKG_LIBS) $(LINUX_SYS) -o $@

# seg_pack writes segment.bin from the published segmentation model (segkit.h).
build/manual/seg_pack: tools/manual/seg_pack.c $(call oc_archives,host,segkit nnkit) $(HOST_LIBS)
	@mkdir -p $(@D)
	$(CC) $(CSTD) $(WARN) -O2 -g $(COMMON_INC) $(HOST_INC) $< $(call oc_archives,host,segkit nnkit) -lm -o $@

# apispec writes the Pulse API's description (API.md §12) from the method
# table and the schemas the daemon is built with, so it links the daemon's
# archives; `make dist PART=api-spec` runs it.
build/apispec: tools/gen/apispec.c $(call oc_archives,host,$(DAEMON_LINK)) $(HOST_LIBS)
	@mkdir -p $(@D)
	$(CC) $(CSTD) $(WARN) -O2 -g $(COMMON_INC) $(HOST_INC) $< -Wl,--start-group $(call oc_archives,host,$(DAEMON_LINK)) \
	    -Wl,--end-group $(HOST_LIBS) $(LINUX_SYS) -o $@

# --- The generators' programs ---------------------------------------------------------------
# tools/gen/<name>.c, run by hand when what it generates from changes, built as
# build/tools/<name> by `make build/tools/<name>`. Each stands alone, over the
# C library and the vendored single-file headers.
build/tools/%: tools/gen/%.c
	@mkdir -p $(@D)
	$(CC) $(CSTD) $(WARN) -O2 -g -Iexternal/stb $< -lm -o $@
