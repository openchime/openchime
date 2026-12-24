#!/usr/bin/env bash
# Emit the licence notices that must accompany a distributed daemon binary.
#
# Building from source never triggered this. Distributing binaries does: mbedTLS
# is Apache-2.0 and jsmn is MIT, and both require their notice to travel with the
# binary. The texts are read from the actual trees the build used rather than
# copied into this script, so they cannot drift from what was linked.
#
# Only what the DAEMON links is listed. termbox2 is TUI-only and lucide is
# client artwork: neither is in openchimed, and claiming otherwise would be its
# own kind of wrong. utf8proc and qrcodegen are in both, the daemon normalizing
# passwords with one and drawing the setup page's QR code with the other.
# Read-aloud (ARCH-111), voice input (ARCH-112) and summaries are in the
# release's daemon, and with them the voice model, Opus, CMUdict-derived data
# and the recognizer; for a daemon built without one, run this with
# TTS=0, STT=0 or SUM=0. The export of a video message (EXPORT, ARCH-135) brings
# libavc, LAME, libvpx and Opus; for a daemon built without it, EXPORT=0.
# Recording calls (CALLREC, CALLS.md §8) brings libvpx and Opus; for a daemon
# built without it, CALLREC=0. Every daemon draws a recording's people with
# stb_image and stb_truetype and the Noto Sans font, compiled in.
#
# Litestream (Apache-2.0) is not here for the same reason: it is a separate
# program, in the container image only, never linked into openchimed nor in
# the tarball this file describes. Its own LICENSE travels beside it in the
# image (tools/packaging/image_context.sh, /usr/share/doc/litestream/LICENSE).
#
#   [TTS=0] [STT=0] [SUM=0] [EXPORT=0] [CALLREC=0] licenses.sh <mbedtls-dir>
#
# LICENSES_LIST=1 prints the path of each text it would include, one per line,
# and nothing else, through these same conditionals rather than a copy, to
# compare with what the daemon's build links.
set -euo pipefail

MBEDTLS_DIR="${1:?usage: licenses.sh <mbedtls-dir>}"
TTS="${TTS:-1}"
STT="${STT:-1}"
SUM="${SUM:-1}"
EXPORT="${EXPORT:-1}"
CALLREC="${CALLREC:-1}"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

LIST="${LICENSES_LIST:-0}"

emit() {
  local name="$1" path="$2"
  if [ "$LIST" = 1 ]; then echo "$path"; return; fi
  if [ ! -f "$path" ]; then
    echo "licenses.sh: missing licence text for ${name}: ${path}" >&2
    echo "licenses.sh: refusing to ship a binary without it" >&2
    exit 1
  fi
  echo
  echo "================================================================================"
  echo "${name}"
  echo "================================================================================"
  echo
  cat "$path"
}

# The plain-text blocks, which a list has no use for.
header() { if [ "$LIST" = 1 ]; then cat >/dev/null; else cat; fi; }

header <<'HEADER'
OpenChime daemon (openchimed)
=============================

Copyright (c) Danny Heskett.

openchimed is free software: you may redistribute it and modify it under the
terms of the GNU Affero General Public License, version 3 or (at your option)
any later version, as published by the Free Software Foundation. It is
distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY --
without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR
PURPOSE. See the licence for the full terms.

The complete corresponding source is at https://github.com/openchime/openchime
and the licence is reproduced below. Note section 13: if you run a modified
openchimed as a network service, its users are entitled to that modified source.

The clients (the rest of libs/ in that repository) are covered by the
same licence; see docs/details/LICENSING.md there.

THIRD-PARTY COMPONENTS
======================

openchimed links the components below. Each is used under the licence reproduced
in full here, as those licences require.

  Mbed TLS 3.6.7   Apache-2.0   TLS transport, TOFU certificate handling,
                                SHA-256, ES256 verification
  Argon2           CC0-1.0 or   password hashing (the reference
    20190702       Apache-2.0   implementation)
  utf8proc         MIT          Unicode normalization of passwords
  SecLists         MIT          the common passwords refused, embedded
                                as data
  jsmn             MIT          JSON tokenizer (OIDC and webhook payloads)
  picohttpparser   MIT          HTTP request parser (webhooks, /healthz)
  QR Code          MIT          the QR code on the second-step setup page
    generator 1.8.0
  Mozilla CA roots MPL-2.0      the root certificates outbound HTTPS verifies
                                against, embedded as data; the source form is
                                external/ca-roots in the repository above
  SQLite 3.53.4    Public       the message database
                   domain
  stb_image,       Public       decoding avatars and drawing names in a
    stb_truetype   domain or    call's recording
                   MIT
  Noto Sans        SIL OFL 1.1  the font a call's recording names people in,
                                embedded as data
  Liberation fonts SIL OFL 1.1  the fonts a PDF's page is drawn with when its
    2.1.5, Noto                 own are not in it; Noto Sans CJK JP is the
    Sans Symbols 2              data in pdf/, the others are embedded
    and CJK JP
  Adobe CMaps and  BSD-3-Clause what the letters of a PDF's fonts are
    glyph list
  libjpeg-turbo    IJG, BSD-3-  decoding and encoding JPEG image previews
    3.2.1          Clause, Zlib
  libspng 0.7.4    BSD-2-Clause decoding and encoding PNG image previews
  miniz 3.1.2      MIT          the zlib libspng's PNG previews use
  libwebp 1.6.0    BSD-3-Clause decoding and encoding WebP image previews
  quickjs-ng       MIT          the JavaScript engine in-workspace apps run on
    0.18.0
  WAMR 2.4.6       Apache-2.0   the WebAssembly interpreter in-workspace apps
                   with LLVM    run on
                   exception
  MicroPython      MIT; its     the Python interpreter in-workspace apps run on
    1.29.0         re1.5 BSD-3-
                   Clause
HEADER

if [ "$TTS" = 1 ]; then
  header <<'HEADER'

and, for read-aloud (built into the binary, its data in tts/):

  The voice model      Apache-2.0   read-aloud's speech, shipped as data in tts/
  Opus 1.6.1           BSD-3-Clause encoding read-aloud's audio
  CMUdict              BSD-style    source of the pronunciation data
HEADER
fi
if [ "$STT" = 1 ]; then
  header <<'HEADER'

and, for voice input (built into the binary, its data in stt/):

  The recognizer       MIT          voice input's speech recognition model and
                                    tokenizer, shipped as data in stt/
HEADER
fi

if [ "$EXPORT" = 1 ]; then
  header <<'HEADER'

and, for the export of a video message (built into the binary; used only when
the operator turns OPENCHIME_H264_EXPORT on, which needs their own H.264 patent
licence):

  libavc 1.10.0        Apache-2.0   encoding H.264
  LAME 3.100           LGPL-2.0-or- encoding MP3; its source is
                       later        external/lame in the repository above
  libvpx 1.17.0        BSD-3-Clause decoding the VP9 a video message holds
  Opus 1.6.1           BSD-3-Clause decoding its audio
HEADER
fi

if [ "$CALLREC" = 1 ]; then
  header <<'HEADER'

and, for recording calls (built into the binary; used unless the operator turns
OPENCHIME_CALL_RECORDING off):

  libvpx 1.17.0        BSD-3-Clause encoding and decoding a recording's VP9
  Opus 1.6.1           BSD-3-Clause encoding and decoding its audio
HEADER
fi

if [ "$SUM" = 1 ]; then
  header <<'HEADER'

and, for summaries: no third-party code. The model (Qwen3.5 2B, Apache-2.0)
  is not in the package: it is fetched from Qwen and converted on first use,
  and its licence is kept beside it.
HEADER
fi

# The daemon's own licence ships with the daemon. It is not a third-party notice
# -- it is the offer of terms that makes redistributing this binary lawful, and
# the AGPL requires it to travel with the work.
emit "openchimed -- GNU Affero General Public License v3.0 or later" "${root}/LICENSE"

emit "Mbed TLS 3.6.7 -- Apache License 2.0" "${MBEDTLS_DIR}/LICENSE"
emit "Argon2 (reference implementation) -- CC0 1.0 or Apache License 2.0" "${root}/external/argon2/LICENSE"
emit "utf8proc -- MIT License, with the Unicode data licence" "${root}/external/utf8proc/LICENSE.md"
emit "SecLists (the common-password list) -- MIT License" "${root}/external/pwlist/LICENSE"
emit "jsmn -- MIT License" "${root}/external/jsmn/LICENSE"
emit "picohttpparser -- MIT License" "${root}/external/picohttpparser/LICENSE"
emit "QR Code generator 1.8.0 -- MIT License" "${root}/external/qrcodegen/LICENSE"
emit "Mozilla CA roots -- Mozilla Public License 2.0" "${root}/external/ca-roots/LICENSE"
emit "SQLite 3.53.4 -- Public Domain" "${root}/external/sqlite/LICENSE"
emit "stb_image and stb_truetype -- Public Domain or MIT License" "${root}/external/stb/LICENSE"
emit "libjpeg-turbo 3.2.1 -- IJG License, BSD 3-Clause License and zlib License" "${root}/external/libjpeg-turbo/LICENSE.md"
emit "libjpeg-turbo 3.2.1 -- the IJG README" "${root}/external/libjpeg-turbo/README.ijg"
emit "libspng 0.7.4 -- BSD 2-Clause License" "${root}/external/libspng/LICENSE"
emit "miniz 3.1.2 -- MIT License" "${root}/external/miniz/LICENSE"
emit "quickjs-ng 0.18.0 -- MIT License" "${root}/external/quickjs-ng/LICENSE"
emit "WAMR 2.4.6 -- Apache License 2.0 with LLVM Exception" "${root}/external/wamr/LICENSE"
emit "MicroPython 1.29.0 -- MIT License" "${root}/external/micropython/LICENSE"
emit "re1.5 (MicroPython's regular expressions) -- BSD 3-Clause License" "${root}/external/re15/LICENSE"
emit "libwebp 1.6.0 -- BSD 3-Clause License" "${root}/external/libwebp/COPYING"
emit "libwebp 1.6.0 -- Additional IP Rights Grant (Patents)" "${root}/external/libwebp/PATENTS"
emit "Noto Sans -- SIL Open Font License 1.1" "${root}/external/fonts/OFL.txt"
emit "Liberation fonts 2.1.5 -- SIL Open Font License 1.1" "${root}/external/fonts/Liberation-LICENSE"
emit "Noto Sans Symbols 2 -- SIL Open Font License 1.1" "${root}/external/fonts/NotoSansSymbols2-OFL.txt"
emit "Noto Sans CJK JP -- SIL Open Font License 1.1" "${root}/libs/pdfkit/data/noto_sans_cjk_jp_license"
emit "Adobe CMap resources and glyph list -- BSD 3-Clause License" "${root}/libs/pdfkit/data/cmaps_license"
emit "The web widget's packages (React, Cloudscape and what they use) -- each under its own" "${root}/build/widget/licenses.txt"

if [ "$TTS" = 1 ]; then
  emit "The voice model -- Apache License 2.0" "${root}/libs/ttskit/data/voice_license"
  emit "Opus 1.6.1 -- BSD 3-Clause License" "${root}/external/opus/COPYING"
  emit "CMU Pronouncing Dictionary -- BSD-style licence" "${root}/libs/ttskit/data/cmudict_license"
fi
if [ "$STT" = 1 ]; then
  emit "The recognizer -- MIT License" "${root}/libs/sttkit/data/recognizer_license"
fi
if [ "$EXPORT" = 1 ]; then
  emit "libavc 1.10.0 -- Apache License 2.0" "${root}/external/libavc/LICENSE"
  emit "libavc 1.10.0 -- NOTICE" "${root}/external/libavc/NOTICE"
  emit "LAME 3.100 -- GNU Library General Public License v2 or later" "${root}/external/lame/COPYING"
  emit "libvpx 1.17.0 -- BSD 3-Clause License" "${root}/external/libvpx/LICENSE"
  emit "libvpx 1.17.0 -- Additional IP Rights Grant (Patents)" "${root}/external/libvpx/PATENTS"
  # Opus once, whichever feature brought it.
  [ "$TTS" = 1 ] || emit "Opus 1.6.1 -- BSD 3-Clause License" "${root}/external/opus/COPYING"
fi
if [ "$CALLREC" = 1 ] && [ "$EXPORT" != 1 ]; then
  # libvpx and Opus once, whichever feature brought them.
  emit "libvpx 1.17.0 -- BSD 3-Clause License" "${root}/external/libvpx/LICENSE"
  emit "libvpx 1.17.0 -- Additional IP Rights Grant (Patents)" "${root}/external/libvpx/PATENTS"
  [ "$TTS" = 1 ] || emit "Opus 1.6.1 -- BSD 3-Clause License" "${root}/external/opus/COPYING"
fi
