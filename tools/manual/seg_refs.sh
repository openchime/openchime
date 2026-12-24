#!/usr/bin/env bash
# tools/manual/seg_refs.sh OUT_DIR
#
# Makes segkit's test pictures and their reference masks (segkit.h,
# docs/details/VENDORS.md) into OUT_DIR, from libs/segkit/tests/test/data/manifest:
#   <name>.rgb   the picture, 256 x 144 RGB bytes: the photograph cropped to
#                16:9 at the manifest's offset and resized
#   <name>.hand  its hand-made person mask, cropped and resized the same,
#                one byte a pixel, 0 or 255 (Open Images' segmentation)
#   <name>.ref   the mask Google's own runtime computes for the picture, 256 x
#                144 little-endian floats: MediaPipe's image segmenter, from
#                its C library, on the pinned model (tools/manual/seg_refs.c),
#                run in a throwaway container with the libraries it needs
#
# Run by hand, once: its outputs are committed (libs/segkit/tests/test/data)
# and no test runs it. Downloads everything into a temporary folder that is
# removed at the end; installs nothing outside the container, which is removed
# too.
# Needs: curl, sha256sum, unzip, ImageMagick's convert and identify, cc, podman
# with the ubuntu:24.04 image.
set -euo pipefail
[ $# -eq 1 ] || { echo "usage: tools/manual/seg_refs.sh OUT_DIR" >&2; exit 2; }
out=$1
root=$(cd "$(dirname "$0")/../.." && pwd)
manifest=$root/libs/segkit/tests/test/data/manifest

MODEL_URL=https://storage.googleapis.com/mediapipe-models/image_segmenter/selfie_segmenter_landscape/float16/latest/selfie_segmenter_landscape.tflite
MODEL_SHA=490e9ea734313e0de10fa0cd9e3c6133e36ea4db2b7a49bde9ef019f72796b8e
WHEEL_URL=https://files.pythonhosted.org/packages/6a/43/228438b0d3758fa2796fc0cdc3e01a6c5a193646c9b0f2bd1260c8008c95/mediapipe-1.5.0-py3-none-manylinux_2_28_x86_64.whl
WHEEL_SHA=$(sed -n 's/^# wheel sha256 //p' "$manifest")
IMAGES=https://s3.amazonaws.com/open-images-dataset/validation
MASKS=https://storage.googleapis.com/openimages/v5/validation-masks

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fetch() {   # fetch URL FILE [SHA256]
    curl -sSfL -m 300 -o "$2" "$1"
    [ -z "${3:-}" ] || echo "$3  $2" | sha256sum -c --quiet - || { echo "$1: not the pinned file" >&2; exit 1; }
}

fetch "$MODEL_URL" "$work/model.tflite" "$MODEL_SHA"
fetch "$WHEEL_URL" "$work/mp.whl" "$WHEEL_SHA"
unzip -q -j "$work/mp.whl" mediapipe/tasks/c/libmediapipe.so -d "$work"
cc -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -O2 "$root/tools/manual/seg_refs.c" -ldl -o "$work/seg_refs"

args=()
mkdir -p "$out"
while read -r name id mask top _; do
    case "$name" in ''|'#'*) continue ;; esac
    fetch "$IMAGES/$id.jpg" "$work/$id.jpg"
    zip=$work/masks-${id:0:1}.zip
    [ -f "$zip" ] || fetch "$MASKS/validation-masks-${id:0:1}.zip" "$zip"
    unzip -q -o "$zip" "$mask" -d "$work"
    read -r w h < <(identify -format '%w %h\n' "$work/$id.jpg")
    # a 16:9 band of the photograph: its whole width, `top` rows down, or, for
    # a photograph wider than that, its whole height, `top` columns in
    if [ $((w * 9)) -le $((h * 16)) ]; then
        cw=$w; ch=$(((w * 9 + 8) / 16)); geo=${cw}x${ch}+0+$top
    else
        ch=$h; cw=$(((h * 16 + 4) / 9)); geo=${cw}x${ch}+$top+0
    fi
    convert "$work/$id.jpg" -auto-orient -crop "$geo" +repage -resize '256x144!' -depth 8 "rgb:$out/$name.rgb"
    convert "$work/$mask" -resize "${w}x${h}!" -crop "$geo" +repage -resize '256x144!' -threshold 50% -depth 8 \
        "gray:$out/$name.hand"
    cp "$out/$name.rgb" "$work/$name.rgb"
    args+=("/w/$name.rgb" "/w/$name.ref")
done < "$manifest"

podman run --rm -v "$work:/w:Z" docker.io/library/ubuntu:24.04 sh -c \
    "apt-get update -qq >/dev/null && apt-get install -y -qq --no-install-recommends libegl1 libgles2 >/dev/null &&
     /w/seg_refs /w/libmediapipe.so /w/model.tflite ${args[*]}"
for a in "${args[@]}"; do
    case "$a" in *.ref) cp "$work/${a#/w/}" "$out/" ;; esac
done
echo "seg_refs: $(ls "$out" | wc -l) files in $out"
