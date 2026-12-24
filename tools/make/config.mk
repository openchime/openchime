# What every rule shares: the commands, the switches, the compiler flags and
# the stamps that make a change of compiler or build id rebuild what it touches.

.PHONY: build build-daemon build-tui build-gui build-web test test-rc test-nightly test-baseline clean dist FORCE
.DELETE_ON_ERROR:
.SUFFIXES:
SHELL := bash
FORCE:

# As many compiles at once as the machine has CPUs and GiB of memory, the
# smaller (tools/build/jobs.sh); a -j<n> on the command line wins (the make that
# takes the lock hands it down as OC_J, since make shows it to a makefile only in
# a recipe). The vendored
# builds and Emscripten take the same count, the -j<n> when there is one.
OC_JOBS := $(or $(OC_J),$(shell tools/build/jobs.sh))
# Set by the make that holds the lock (MAKELEVEL 1); a make it starts shares
# its job server.
ifeq ($(MAKELEVEL),1)
MAKEFLAGS += -j$(OC_JOBS)
endif
export OC_JOBS
export EMCC_CORES := $(OC_JOBS)

# The switches (docs/MAKE.md, "Switches").
HOST_ARCH    := $(shell uname -m)
ARCH         ?= $(HOST_ARCH)
PART         ?=
PKG_VERSION  ?= 0
OC_BUILD_ID  ?=
OC_BUILD_NUM ?=
SHARD        ?=

# -Werror everywhere: a warning is a failure. An exception is one flag on one
# submodule (tools/make/libs.mk), with the reason beside it.
WARN   := -Wall -Wextra -Werror
CSTD   := -std=c11 -D_GNU_SOURCE -DUTF8PROC_STATIC -DSPNG_STATIC
CC     := cc
AR     := ar

# The build id (ARCH-20): compiled into the sources that include
# ocw/build_id.h, which are recompiled when it changes; "dev" when unset.
BUILD_ID_STAMP := build/.build_id
BUILD_ID_DEF   := $(if $(OC_BUILD_ID),-DOCW_BUILD_ID='"$(OC_BUILD_ID)"')
BUILD_ID_SRC   := $(shell grep -rl --include='*.c' 'ocw/build_id.h' libs)
$(BUILD_ID_STAMP): FORCE
	@mkdir -p $(@D)
	@printf '%s\n' '$(OC_BUILD_ID)' | cmp -s - $@ || printf '%s\n' '$(OC_BUILD_ID)' > $@

# A file holding a command line, rewritten only when the line changes: what a
# compiler change recompiles through.
#   $(call oc_stamp,<file>,<line>)
define oc_stamp
$(1): FORCE
	@mkdir -p $$(@D)
	@printf '%s\n' '$(2)' | cmp -s - $$@ || printf '%s\n' '$(2)' > $$@
endef

# The system packages a recipe needs, checked first, naming what is missing.
#   $(call oc_need_pkgs,<what>,<pkg-config names>)
oc_need_pkgs = @missing=; for p in $(2); do pkg-config --exists $$p 2>/dev/null || missing="$$missing $$p"; done; \
    if [ -n "$$missing" ]; then echo "openchime: $(1) needs the development packages of:$$missing (pkg-config names)" >&2; exit 1; fi
