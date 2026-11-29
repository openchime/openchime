# The release's artifacts (docs/details/TESTING.md, "The release's artifacts"):
# each built as a release ships it and then checked, in the release-candidate
# only, in CI (release-candidate.yml; test.yml for the Linux client). This is
# how a release is built, not a test suite: the suite is `make test`.
#
#   make dist PART=<part>   builds that artifact, then runs its checks
#
#   packages  the release's daemon for ARCH (gcc 12, glibc 2.35) with its data,
#             and the .deb, .rpm and tarball from it under PKG_VERSION, in
#             DIST; then the glibc floor, one binary in all three, speech, the
#             .deb installed and speaking, and its unit file
#   image     the image IMAGE, laid from the tree IMAGE_TREE (a tarball
#             packaging/image-context.sh takes) for PKG_ARCH; then it starts,
#             and its database replicates and restores
#   windows   the Windows GUI and TUI, and the installer and MSIX from them
#             under PKG_VERSION, in WIN_DIST; then their version resources,
#             the installer and the MSIX
#   linux-client
#             the Linux GUI for ARCH as the release builds it (gcc 12), twice:
#             against Ubuntu 24.04's libraries (the machine's for x86_64, the
#             pinned arm64 sysroot's for aarch64), packaged as the .deb and the
#             .rpm, and against the pinned Freedesktop SDK, assembled as the
#             Flatpak; then the desktop entry and the metainfo validate, the
#             packages hold the client for ARCH with the dependencies they
#             declare, the .deb's client says its version where it can run, and
#             the Flatpak names its runtime and its sandbox
#             (scripts/dist/linux_client.sh)
#
# The checks are scripts in scripts/dist/. A check on a binary or an image
# this machine cannot run says so and skips it (the arm64 package and image,
# on an x86 runner).
DIST_SWITCHES := $(SUITE_SWITCHES) REMEMBER=0
DIST_PARTS    := packages image windows linux-client
PKG_ARCH    ?= $(if $(filter aarch64,$(ARCH)),arm64,amd64)
PKG_VERSION ?= 0
DIST        ?= dist/linux-$(PKG_ARCH)
WIN_BIN     := build
WIN_DIST    ?= dist/windows-x64
# One part, named; refused outside CI.
dist:
	@scripts/dist/require_ci.sh $@
	@[ -n "$(filter $(PART),$(DIST_PARTS))" ] && [ "$(words $(PART))" = 1 ] || { echo "make dist: PART is one of: $(DIST_PARTS)" >&2; exit 2; }
	+@$(MAKE) --no-print-directory dist-build-$(PART)
	+@$(MAKE) --no-print-directory dist-check-$(PART)

# --- packages -----------------------------------------------------------------
# One binary per architecture feeds the .deb, the .rpm, the tarball and the
# image: the daemon as the release builds it (RELEASE=1; ARCH=aarch64
# cross-builds arm64's), with its data and the web client's wasm beside it.
dist-build-packages:
	+@$(MAKE) --no-print-directory RELEASE=1 $(DIST_SWITCHES) daemon
	rm -rf $(DIST) && mkdir -p $(DIST)
	cp $(BIN) $(DIST)/openchimed
	cp -r tts stt web $(DIST)/
	packaging/build-rpm.sh     $(PKG_VERSION) $(PKG_ARCH) $(DIST)/openchimed $(DIST) >/dev/null
	packaging/build-deb.sh     $(PKG_VERSION) $(PKG_ARCH) $(DIST)/openchimed $(DIST)
	packaging/build-tarball.sh $(PKG_VERSION) $(PKG_ARCH) $(DIST)/openchimed $(DIST)
dist-check-packages:
	scripts/dist/glibc_floor.sh $(DIST)/openchimed
	scripts/dist/same_binary.sh $(DIST) $(PKG_VERSION) $(PKG_ARCH)
	scripts/test/suite/speech.sh $(DIST)/openchimed
	scripts/dist/package.sh $(DIST) $(PKG_VERSION) $(PKG_ARCH)
	scripts/dist/unit_file.sh $(DIST)/openchimed

# --- image --------------------------------------------------------------------
# Built with buildah, not docker: the packaged tree laid onto a glibc base
# (Dockerfile), no compile inside, so an arm64 image comes off an x86 runner.
dist-build-image:
	@[ -n "$(IMAGE)" ] && [ -n "$(IMAGE_TREE)" ] || { echo "make dist PART=image: IMAGE and IMAGE_TREE name the image and the tree" >&2; exit 2; }
	packaging/image-context.sh $(IMAGE_TREE) image
	buildah build --arch $(PKG_ARCH) -f Dockerfile -t $(IMAGE) image
dist-check-image:
	@[ -n "$(IMAGE)" ] || { echo "make dist PART=image: IMAGE names the image" >&2; exit 2; }
	scripts/dist/image.sh $(IMAGE)
	scripts/dist/db_restore.sh $(IMAGE)

# --- windows ------------------------------------------------------------------
# Cross-compiled as `make build` does, then packaged on Linux: NSIS
# (makensis) and makemsix (packaging/build-windows.sh), unsigned.
dist-build-windows:
	+@$(MAKE) --no-print-directory windows
	packaging/build-windows.sh $(PKG_VERSION) $(WIN_BIN) $(WIN_DIST)
dist-check-windows:
	scripts/dist/windows.sh $(WIN_BIN) $(WIN_DIST) $(PKG_VERSION)

# --- linux-client -------------------------------------------------------------
# The Linux client's packages for ARCH, built on Ubuntu 24.04 (ARCH-20): the
# .deb and the .rpm carry one binary, built against Ubuntu 24.04's libraries,
# and the Flatpak another, built against the SDK of the runtime it runs on
# (mk/linux.mk, "Sysroots"). aarch64 is cross-compiled, with no emulation:
# the arm64 libraries are a sysroot's, never packages installed on the
# machine. Only this part's own files in DIST are replaced, so it can share
# DIST with the packages part, and with the other architecture's.
LINUX_CLIENT_MAKE    = $(MAKE) --no-print-directory RELEASE=1 REMEMBER=0
LINUX_CLIENT_DEB_BIN = $(LINUX_GUI_BIN)
LINUX_CLIENT_FP_BIN  = build$(BUILD_SUFFIX)/$(notdir $(FLATPAK_SYSROOT))/openchime-gui
LINUX_CLIENT_RPM_ARCH := $(if $(filter aarch64,$(ARCH)),aarch64,x86_64)
dist-build-linux-client:
	+@$(LINUX_CLIENT_MAKE) linux-gui
	+@$(LINUX_CLIENT_MAKE) LINUX_SYSROOT=$(FLATPAK_SYSROOT) linux-gui
	mkdir -p $(DIST)
	rm -rf $(DIST)/openchime_$(PKG_VERSION)_$(PKG_ARCH).deb $(DIST)/openchime-$(PKG_VERSION)-1.$(LINUX_CLIENT_RPM_ARCH).rpm \
	    $(DIST)/io.openchime.OpenChime-$(PKG_VERSION)-$(ARCH).flatpak
	packaging/build-client-rpm.sh     $(PKG_VERSION) $(PKG_ARCH) $(LINUX_CLIENT_DEB_BIN) $(DIST) >/dev/null
	packaging/build-client-deb.sh     $(PKG_VERSION) $(PKG_ARCH) $(LINUX_CLIENT_DEB_BIN) $(DIST)
	packaging/build-client-flatpak.sh $(PKG_VERSION) $(ARCH) $(LINUX_CLIENT_FP_BIN) $(DIST)
dist-check-linux-client:
	scripts/dist/linux_client.sh $(DIST) $(PKG_VERSION) $(ARCH)
