# The Windows clients, cross-compiled with llvm-mingw: build/openchime.exe
# (the graphical client, its debug information in build/openchime.debug) and
# build/openchime-tui.exe (the terminal client). Their version resource
# carries the build id and OC_BUILD_NUM.

WINDRES    := $(LLVM_MINGW_DIR)/bin/x86_64-w64-mingw32-windres
WINOBJCOPY := $(LLVM_MINGW_DIR)/bin/x86_64-w64-mingw32-objcopy

win_DIR  := build/win
win_CC   := $(MINGW_CC) $(CSTD) $(WARN) -O2 -g -D_WIN32_WINNT=0x0601 $(COMMON_INC) $(WIN_INC)
win_AR   := $(LLVM_MINGW_DIR)/bin/x86_64-w64-mingw32-ar
win_PLAT := win32 native
win_DEPS := $(MINGW_CC) $(WIN_DEPS)
$(eval $(call oc_flavour,win))

# The version resource, and each program's resources over it.
WINDRES_ARGS := -I libs/ocplat/src -I libs/ocplat/data -I libs/ocgui/src -I libs/ocgui/data \
                --define OC_BUILD_NUM=$(or $(OC_BUILD_NUM),0) --define OC_BUILD_ID_TOKEN=$(or $(OC_BUILD_ID),dev)
build/win/openchime_tui.res.o: libs/octui/data/openchime_tui.rc libs/ocplat/data/version_info.rc $(BUILD_ID_STAMP) | $(MINGW_CC)
	@mkdir -p $(@D)
	$(WINDRES) $(WINDRES_ARGS) $< -O coff -o $@
build/win/openchime.res.o: libs/ocgui/data/openchime.rc libs/ocplat/src/ocp/openchime_res.h libs/ocgui/data/openchime.ico \
                           libs/ocplat/data/version_info.rc $(BUILD_ID_STAMP) | $(MINGW_CC)
	@mkdir -p $(@D)
	$(WINDRES) $(WINDRES_ARGS) $< -O coff -o $@

WIN_SYS     := -lws2_32 -ldnsapi -lbcrypt -lcrypt32 -lole32 -ladvapi32 -lshell32
WIN_GUI_SYS := -lcomdlg32 -ld2d1 -ldwrite -lwindowscodecs -ldwmapi -limm32 -lmfplat -lmfreadwrite -lmf -lmfuuid \
               -luuid -lpthread -lm -lkernel32 -luser32 -lgdi32 -lwinmm -loleaut32 -lversion -lsetupapi -ldinput8
# What the terminal client's read-aloud adds (ocav, miniaudio, libvpx's threads).
WIN_TUI_SYS := -lpthread -lwinmm -luuid -lm -lmfplat -lmfreadwrite -lmf -lmfuuid
# No timestamp in the header: the same source makes the same executable.
WIN_LDFLAGS := -static -Wl,--no-insert-timestamp

$(eval $(call oc_link_rule,build/openchime-tui.exe,win,octui,ocui,$(filter-out ext_termbox2,$(TUI_LINK)),$(WIN_LIBS) build/win/openchime_tui.res.o,build/win/openchime_tui.res.o $(WIN_LIBS) $(WIN_SYS) $(WIN_TUI_SYS) $(WIN_LDFLAGS)))
$(eval $(call oc_link_rule,build/win/openchime.exe,win,ocgui,ocg,$(GUI_LINK),$(WIN_LIBS) build/win/openchime.res.o,-mwindows build/win/openchime.res.o $(WIN_LIBS) -L$(WIN_SDL3)/lib -lSDL3 $(WIN_SYS) $(WIN_GUI_SYS) $(WIN_LDFLAGS)))

# The graphical client with its debug information apart, linked to it.
build/openchime.exe: build/win/openchime.exe
	$(WINOBJCOPY) --only-keep-debug $< build/openchime.debug
	$(WINOBJCOPY) --strip-debug --strip-unneeded $< $@
	$(WINOBJCOPY) --add-gnu-debuglink=build/openchime.debug $@
