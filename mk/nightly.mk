# The nightly suite (docs/details/TESTING.md, "The nightly suite"): coverage-
# guided fuzzing and ThreadSanitizer, run once a night by
# .github/workflows/nightly.yml on openchime/openchime's free runners, and in
# neither `make build` nor `make test` nor the release-candidate. It gates
# nothing. Its scripts are scripts/nightly/.
#
#   make build-nightly                          every fuzzing harness, and the
#                                               test binary under ThreadSanitizer
#   make test-nightly HARNESS=<harness>         one harness's night: replay, an
#                                               hour of fuzzing, the corpus kept
#   make test-nightly PART=threads              the suites that start threads,
#                                               under ThreadSanitizer
#   make print-fuzz-harnesses                   FUZZ_HARNESSES (mk/sources.mk),
#                                               the nightly run's matrix
#
# NIGHTLY_STORE is the directory the night's corpus, history and findings go
# in (build/nightly-store unless given); the workflow restores it from the
# last night's artifacts first (scripts/nightly/restore.sh).
NIGHTLY_STORE ?= build/nightly-store

print-fuzz-harnesses:
	@echo $(FUZZ_HARNESSES)

build-nightly: $(patsubst %,build/fuzz/%,$(FUZZ_HARNESSES)) $(TSAN_BIN)

test-nightly:
	@[ -n "$(HARNESS)$(PART)" ] && [ -z "$(HARNESS)" -o -z "$(PART)" ] || { echo "make test-nightly: HARNESS=<one of: $(FUZZ_HARNESSES)>, or PART=threads" >&2; exit 2; }
ifneq ($(HARNESS),)
	@[ -n "$(filter $(HARNESS),$(FUZZ_HARNESSES))" ] || { echo "make test-nightly: HARNESS is one of: $(FUZZ_HARNESSES)" >&2; exit 2; }
	+@$(MAKE) --no-print-directory build/fuzz/$(HARNESS)
	scripts/nightly/fuzz.sh $(HARNESS) $(NIGHTLY_STORE) $(FUZZ_DICT_$(HARNESS))
else
	@[ "$(PART)" = threads ] || { echo "make test-nightly: PART is threads" >&2; exit 2; }
	+@$(MAKE) --no-print-directory $(TSAN_BIN)
	scripts/nightly/tsan.sh $(NIGHTLY_STORE)
endif
