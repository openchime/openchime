#!/usr/bin/env bash
# tools/dist/speech.sh [binary] [build-id]
#
# Read-aloud and voice input work from a binary and the data beside it: a
# render by the binary from its tts/ data, verified, and voice input hearing
# it from its stt/ data -- judged on words, with a tolerance
# (lib/heard_matches.sh), not on the exact string. With a build id given, the
# binary must also report that build. On a binary this machine cannot run, it
# says so and checks nothing.
#
# Needs: the binary (default ./openchimed) and its data.
# Run by: make test (on the build's daemon) and make dist PART=packages (on
# the release's binary and on the installed package).
. "$(dirname "$0")/../common.sh"
bin=${1:-build/openchimed}
id=${2:-}
have "$bin" "make build makes it"
if ! runnable "$bin"; then echo "$TEST: $bin is not for this machine ($(uname -m)); not run"; exit 0; fi
if [ -n "$id" ]; then
    ver=$("$bin" --version)
    grep -q "^openchimed ${id} " <<<"$ver" || fail "$bin reports '$ver', not build ${id}"
fi
wav=$(mktemp --suffix=.wav)
trap 'rm -f "$wav"' EXIT
said="This build speaks."
"$bin" --tts-say expr-voice-2-f "$said" "$wav"
heard=$("$bin" --stt-hear "$wav")
echo "heard: $heard"
tools/dist/heard_matches.sh "$said" "$heard" || fail "$bin did not hear what it said"
ok "$bin spoke and heard itself"
