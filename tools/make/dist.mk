# The release's artifacts (RELEASING.md), built and checked by
# `make dist PART=<part>`, into build/dist/:
#   packages      the daemon's .deb, .rpm and tarball, build/dist/linux-<arch>/
#   image         the container image's context, build/image/, from the tarball, and the image
#   windows       the Windows clients' installer, build/dist/windows-x64/
#   linux-client  the Linux client's .deb, .rpm and Flatpak, build/dist/linux-<arch>/
#   api-spec      the Pulse API's description (API.md §12), build/dist/api/openapi.json
#                 and asyncapi.json, as release PKG_VERSION
# ARCH picks the architecture (x86_64 or aarch64), PKG_VERSION the release
# number the packages carry, OC_BUILD_ID the build they report.

DIST_PARTS := packages image windows linux-client api-spec
PKG_ARCH   := $(if $(filter aarch64,$(ARCH)),arm64,amd64)
RPM_ARCH   := $(if $(filter aarch64,$(ARCH)),aarch64,x86_64)
DIST       := build/dist/linux-$(PKG_ARCH)
WIN_DIST   := build/dist/windows-x64
IMAGE      := openchime:$(PKG_VERSION)-$(PKG_ARCH)

# --- The release's daemon -----------------------------------------------------------
# GCC 12, so its glibc floor is the oldest distribution's the packages claim
# (tools/dist/glibc_floor.sh), stripped; arm64 cross-built.
REL      := $(if $(filter aarch64,$(ARCH)),ARM,HOST)
rel_DIR  := build/rel-$(ARCH)
rel_CC   := $(if $(filter aarch64,$(ARCH)),$(ARM_CC),gcc-12) $(CSTD) $(WARN) -O2 $(COMMON_INC) $($(REL)_INC)
rel_AR   := $(if $(filter aarch64,$(ARCH)),aarch64-linux-gnu-ar,$(AR))
rel_PLAT := linux native
rel_DEPS := $($(REL)_DEPS)
$(eval $(call oc_flavour,rel))
$(eval $(call oc_link_rule,$(rel_DIR)/openchimed,rel,openchimed,ocd,$(DAEMON_LINK),$($(REL)_LIBS),$($(REL)_LIBS) $(LINUX_SYS) -Wl$(comma)--strip-all))

# --- The release's Linux client ------------------------------------------------------
# Built twice: against the distribution's libraries for the .deb and .rpm
# (for arm64, an Ubuntu arm64 sysroot), and against the Flatpak runtime's
# for the Flatpak, each with SDL3 built against the same.
include tools/packaging/linux_client/freedesktop_runtime.conf
UBUNTU_ARM64_SYSROOT := build/deps/sysroot-ubuntu-24.04-arm64
FLATPAK_SYSROOT      := build/deps/freedesktop-sdk-$(FREEDESKTOP_BRANCH)-$(ARCH)
$(UBUNTU_ARM64_SYSROOT)/.pinned:
	tools/build/sysroot_ubuntu_arm64.sh
	@touch -c $@
build/deps/freedesktop-sdk-%/.pinned:
	tools/build/freedesktop_sdk.sh $(lastword $(subst -, ,$*))

#   $(call oc_client_flavour,<flavour>,<sysroot or empty>)
define oc_client_flavour
$(1)_SYSROOT := $(if $(2),$(abspath $(2)))
$(1)_SDL3    := build/deps/sdl3-3.4.14$(if $(2),-$(notdir $(2)))
$(1)_PKGCFG  := $(if $(2),PKG_CONFIG_SYSROOT_DIR=$(abspath $(2)) PKG_CONFIG_LIBDIR=$(abspath $(2))/usr/lib/$(ARCH)-linux-gnu/pkgconfig:$(abspath $(2))/usr/lib/pkgconfig:$(abspath $(2))/usr/share/pkgconfig )pkg-config
$(1)_DIR  := build/$(1)-$(ARCH)
$(1)_CC   := $$(firstword $$(rel_CC)) $(if $(2),--sysroot=$(abspath $(2))) $(CSTD) $(WARN) -O2 -g $(COMMON_INC) $$($(REL)_INC) -I$$($(1)_SDL3)/include
$(1)_AR   := $$(rel_AR)
$(1)_PLAT := linux native
$(1)_DEPS := $$($(REL)_DEPS) $$($(1)_SDL3)/lib/libSDL3.a $(if $(2),$(2)/.pinned)
$(foreach l,ocgui ocplat ocav sdltext,$(1)_LIBS_$(l) = $$(shell $$($(1)_PKGCFG) --cflags $$(LINUX_PKGS))
)
$$(if $(2),$$(eval $$($(1)_SDL3)/lib/libSDL3.a: | $(2)/.pinned ; CC='$$$$(firstword $$$$(rel_CC))' OC_ARCH=$$(ARCH) OC_SYSROOT=$(2) tools/build/sdl3_linux.sh))
$$(eval $$(call oc_flavour,$(1)))
$$(eval $$(call oc_link_rule,$$($(1)_DIR)/openchime-gui,$(1),ocgui,ocg,$$(GUI_LINK),$$($(REL)_LIBS) $$($(1)_SDL3)/lib/libSDL3.a,$(if $(2),--sysroot=$(abspath $(2))) $$($(REL)_LIBS) $$($(1)_SDL3)/lib/libSDL3.a $$$$(shell $$($(1)_PKGCFG) --libs $$(LINUX_PKGS)) $$(LINUX_SYS)))
endef
$(eval $(call oc_client_flavour,client,$(if $(filter aarch64,$(ARCH)),$(UBUNTU_ARM64_SYSROOT))))
$(eval $(call oc_client_flavour,flatpak,$(FLATPAK_SYSROOT)))

# --- The parts ----------------------------------------------------------------------------
# `make dist PART=<part>` is one rule of five, the one PART names: its
# prerequisites are that artifact's, its recipe builds and checks it.
ifeq ($(PART),packages)
dist: $(rel_DIR)/openchimed build/tts/manifest build/stt/manifest build/pdf/noto_sans_cjk_jp.otf $(WEB_JS)
	rm -rf $(DIST) && mkdir -p $(DIST)
	cp $(rel_DIR)/openchimed $(DIST)/openchimed
	cp -r build/tts build/stt build/pdf $(DIST)/
	mkdir -p $(DIST)/web && cp build/web/openchime.wasm build/web/openchime.wasm.gz $(DIST)/web/
	tools/packaging/build_rpm.sh     $(PKG_VERSION) $(PKG_ARCH) $(DIST)/openchimed $(DIST) >/dev/null
	tools/packaging/build_deb.sh     $(PKG_VERSION) $(PKG_ARCH) $(DIST)/openchimed $(DIST)
	tools/packaging/build_tarball.sh $(PKG_VERSION) $(PKG_ARCH) $(DIST)/openchimed $(DIST)
	tools/dist/glibc_floor.sh $(DIST)/openchimed
	tools/dist/no_test_seams.sh $(wildcard $(rel_DIR)/lib/lib*.a)
	tools/dist/same_binary.sh $(DIST) $(PKG_VERSION) $(PKG_ARCH)
	tools/dist/speech.sh $(DIST)/openchimed "$(OC_BUILD_ID)"
	tools/dist/package.sh $(DIST) $(PKG_VERSION) $(PKG_ARCH) "$(OC_BUILD_ID)"
	tools/dist/unit_file.sh $(DIST)/openchimed
else ifeq ($(PART),image)
# From the packages' tarball, which `make dist PART=packages` left in build/dist/.
dist:
	tools/packaging/image_context.sh $(DIST)/openchimed-$(PKG_VERSION)-linux-$(PKG_ARCH).tar.gz build/image
	buildah build --format docker --arch $(PKG_ARCH) -f Dockerfile -t $(IMAGE) build/image
	tools/dist/image.sh $(IMAGE)
	tools/dist/db_restore.sh $(IMAGE)
else ifeq ($(PART),windows)
dist: build/openchime.exe build/openchime-tui.exe
	tools/packaging/build_windows.sh $(PKG_VERSION) build $(WIN_DIST)
	tools/dist/windows.sh build $(WIN_DIST) $(PKG_VERSION) "$(OC_BUILD_NUM)" "$(OC_BUILD_ID)"
else ifeq ($(PART),linux-client)
dist: $(client_DIR)/openchime-gui $(flatpak_DIR)/openchime-gui
	mkdir -p $(DIST)
	rm -f $(DIST)/openchime_$(PKG_VERSION)_$(PKG_ARCH).deb $(DIST)/openchime-$(PKG_VERSION)-1.$(RPM_ARCH).rpm \
	    $(DIST)/io.openchime.OpenChime-$(PKG_VERSION)-$(ARCH).flatpak
	tools/packaging/build_client_rpm.sh     $(PKG_VERSION) $(PKG_ARCH) $(client_DIR)/openchime-gui $(DIST) >/dev/null
	tools/packaging/build_client_deb.sh     $(PKG_VERSION) $(PKG_ARCH) $(client_DIR)/openchime-gui $(DIST)
	tools/packaging/build_client_flatpak.sh $(PKG_VERSION) $(ARCH) $(flatpak_DIR)/openchime-gui $(DIST)
	tools/dist/linux_client.sh $(DIST) $(PKG_VERSION) $(ARCH)
else ifeq ($(PART),api-spec)
# Written only when well-formed: build/apispec refuses a document that does not
# parse, or whose schemas say what the validator cannot check.
dist: build/apispec
	rm -rf build/dist/api && mkdir -p build/dist/api
	build/apispec openapi  $(PKG_VERSION) > build/dist/api/openapi.json
	build/apispec asyncapi $(PKG_VERSION) > build/dist/api/asyncapi.json
else
dist:
	@echo "make dist: PART is one of: $(DIST_PARTS)" >&2; exit 2
endif

# --- Clean ----------------------------------------------------------------------------------
# Everything built, but build/deps/ (the toolchains and vendored builds) and
# the compiled speech models.
clean:
	find build -mindepth 1 -maxdepth 1 ! -name deps ! -name tts ! -name stt ! -name .lock -exec rm -rf {} +
