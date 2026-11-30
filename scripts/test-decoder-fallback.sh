#!/bin/sh
# Requires a working H264 hardware decoder and the bundled Linux FFmpeg build.
set -eu
cd "$(dirname "$0")/.."
root=$PWD
module=${1:-build/out/vesktop_media.node}
electron=${ELECTRON:-../../node_modules/electron/dist/electron}
case $electron in /*) ;; *) electron=$root/$electron ;; esac
ffmpeg=$root/third_party/ffmpeg
prefix=$ffmpeg/prefix
work=$(mktemp -d "$root/build/decoder-fault.XXXXXX")
trap 'rm -rf "$work"' EXIT

cp "$module" "$work/vesktop_media.node"
objcopy --redefine-sym av_vesktop_hw_decode_receive=vesktop_real_hw_receive \
    "$ffmpeg/build/vesktop_hw_decode.o" "$work/decode.o"
${CC:-cc} -shared -O2 -fPIC -I"$prefix/include" -o "$work/libvesktop_ffmpeg.so" tools/decoder-fault.c \
    -Wl,--whole-archive "$prefix/lib/libavcodec_vm.a" "$prefix/lib/libavutil_vm.a" -Wl,--no-whole-archive \
    "$ffmpeg/build/vesktop_hw.o" "$work/decode.o" "$ffmpeg/build/vesktop_va.o" \
    "$prefix/lib/libx264.a" "$prefix/lib/libx265.a" -Wl,-Bsymbolic \
    -Wl,--version-script="$ffmpeg/build/exports.map" -Wl,-z,noexecstack -lstdc++ -lm -lpthread -ldl

cd "$work"
for codec in H264 H265; do
    ELECTRON_RUN_AS_NODE=1 VESKTOP_MEDIA_DECODER=hardware VESKTOP_MEDIA_PROBE_DMABUF=0 \
        VESKTOP_MEDIA_TEST_PACKED_FORMAT=NV12,I420 timeout 30 "$electron" "$root/tools/fake-sfu.js" \
        "$work/vesktop_media.node" --seconds 5 --recv-video "$codec" >"$work/run.log" 2>&1 ||
        { cat "$work/run.log"; exit 1; }
    cat "$work/run.log"
    log=$(sed -n 's/^.*native logs in //p' "$work/run.log" | tail -n 1)
    grep 'decoder device pool: removed context after device I/O error' "$log/vesktop_media.log"
    grep 'receive failed (-5)' "$log/vesktop_media.log"
    test "$(grep -c 'decoder fallback:.* -> software' "$log/vesktop_media.log")" = 1
    grep 'inbound video from 222:.*"decoder":"FFmpeg"' "$work/run.log"
done
