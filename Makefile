# OpenChime's build. The commands are docs/MAKE.md's and no others; the rules
# are in tools/make/, one file per concern; everything the build writes is
# under build/ (docs/STRUCTURE.md §7).
#
#   make build        everything: the daemon, the clients, their harness copies, the test binaries, the harnesses
#   make test         the pull request's suite: the test suite (it builds build/tests alone)
#   make test-rc      the release-candidate's: the test suite, the end-to-end proof,
#                     the fuzzing harnesses' known inputs and a short thread run
#   make test-nightly the nightly's: hours of fuzzing and both sanitizers, SHARD=<shard>
#   make test-baseline a new baseline for the end-to-end proof
#   make clean        everything built, but build/deps/ and the compiled speech models
#   make dist         one of the release's artifacts, PART=<part>
#   make build-daemon, build-tui, build-gui, build-web   one part of the build
#   make <file>       that file and what it needs

.DEFAULT_GOAL := build
OC_GOALS := $(or $(MAKECMDGOALS),build)

# One build at a time on a machine: the goals asked for are made by one make
# that holds build/.lock for as long as it runs. A dry run (make -n) takes no
# lock.
ifeq ($(OC_LOCKED)$(findstring n,$(firstword -$(MAKEFLAGS))),)
.PHONY: $(OC_GOALS) locked
$(OC_GOALS): locked ; @:
locked:
	@mkdir -p build
	+@OC_LOCKED=1 OC_J='$(patsubst -j%,%,$(filter -j%,$(MAKEFLAGS)))' flock build/.lock $(MAKE) --no-print-directory $(OC_GOALS)
else
include tools/make/config.mk
include tools/make/deps.mk
include tools/make/libs.mk
include tools/make/web.mk
include tools/make/programs.mk
include tools/make/windows.mk
include tools/make/tests.mk
include tools/make/dist.mk
endif
