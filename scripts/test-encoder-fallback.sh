#!/bin/sh
# Linux integration test with real NVENC and one injected FFmpeg frame error.
set -eu
cd "$(dirname "$0")/.."
root=$PWD
module=${1:-build/out/vesktop_media.node}
electron=${ELECTRON:-../../node_modules/electron/dist/electron}
case $electron in /*) ;; *) electron=$root/$electron ;; esac
ffmpeg=$root/third_party/ffmpeg
prefix=$ffmpeg/prefix
work=$(mktemp -d "$root/build/encoder-fault.XXXXXX")
trap 'rm -rf "$work"' EXIT

cp "$module" "$work/vesktop_media.node"
objcopy --redefine-sym avcodec_send_frame=vesktop_real_send "$prefix/lib/libavcodec_vm.a" "$work/libavcodec.a"
${CC:-cc} -shared -O2 -fPIC -I"$prefix/include" -o "$work/libvesktop_ffmpeg.so" tools/encoder-fault.c \
    -Wl,--whole-archive "$work/libavcodec.a" "$prefix/lib/libavutil_vm.a" -Wl,--no-whole-archive \
    "$ffmpeg/build/vesktop_hw.o" "$ffmpeg/build/vesktop_hw_decode.o" "$ffmpeg/build/vesktop_va.o" \
    "$prefix/lib/libx264.a" "$prefix/lib/libx265.a" -Wl,-Bsymbolic \
    -Wl,--version-script="$ffmpeg/build/exports.map" -Wl,-z,noexecstack -lstdc++ -lm -lpthread -ldl

cd "$work"
if [ "${VV_TEST_CUDA_NATIVE_ONLY:-0}" = 1 ]; then
    if [ "${VV_TEST_CUDA_RETRY:-0}" = 1 ]; then
        for codec in H264 H265; do
            case "$codec" in H264) encoder=h264_nvenc ;; H265) encoder=hevc_nvenc ;; esac
            VESKTOP_MEDIA_CUDA_CAPTURE=1 VESKTOP_MEDIA_TEST_CUDA_CAMERA=1 VESKTOP_MEDIA_ENCODER=nvenc \
                VESKTOP_MEDIA_DECODER=software VESKTOP_MEDIA_ENCODER_TIMING=1 ELECTRON_RUN_AS_NODE=1 \
                timeout 30 "$electron" "$root/tools/fake-sfu.js" "$work/vesktop_media.node" \
                --seconds 9 --video "$codec" --require-continuous-video > "$work/retry.log" 2>&1 \
                || { cat "$work/retry.log"; exit 1; }
            log=$(sed -n 's/^.*native logs in //p' "$work/retry.log" | tail -n 1)
            echo "Retry logs: $log"
            grep 'outbound continuity:' "$work/retry.log"
            awk -v encoder="$encoder" -v hybridFault="${VESKTOP_MEDIA_TEST_ENCODER_FAULT_HYBRID:-}" '
                index($0, "NVENC input " encoder " 1280x720:") {
                    if (phase == 0 && /CUDA frames=15 I420 bytes accepted=0/) phase = 1
                    else if (phase == 1 && /CUDA frames=0 I420 bytes accepted=[1-9]/) phase = 2
                    else if (phase == 2 && /CUDA frames=[1-9][0-9]* I420 bytes accepted=0/) phase = 3
                }
                hybridFault && phase == 1 && index($0, "encoder fallback: " encoder " ->") { phase = 2 }
                END { exit phase != 3 }
            ' "$log/vesktop_media.log"
        done
        exit 0
    fi
    for codec in H264 H265; do
        case "$codec" in H264) encoder=h264_nvenc ;; H265) encoder=hevc_nvenc ;; esac
        VESKTOP_MEDIA_CUDA_CAPTURE=1 VESKTOP_MEDIA_TEST_CUDA_CAMERA=1 VESKTOP_MEDIA_ENCODER=nvenc \
            VESKTOP_MEDIA_DECODER=software VESKTOP_MEDIA_ENCODER_TIMING=1 VESKTOP_MEDIA_TEST_ENCODER_FAULT_WIDTH=1280 \
            ELECTRON_RUN_AS_NODE=1 timeout 30 "$electron" "$root/tools/fake-sfu.js" "$work/vesktop_media.node" \
            --seconds 5 --video "$codec" --golive-camera --layers 2 --require-live-layers --video-bitrate 1000000 \
            > "$work/native.log" 2>&1 || { cat "$work/native.log"; exit 1; }
        grep 'outbound layers:' "$work/native.log"
        log=$(sed -n 's/^.*native logs in //p' "$work/native.log" | tail -n 1)
        native="$log/vesktop_media.log"
        test "$(grep -Fc "$encoder: CUDA frame encoding failed, using hybrid input" "$native")" = 1
        grep -E "NVENC input $encoder 1280x720: CUDA frames=15 I420 bytes accepted=0" "$native"
        grep -E "NVENC input $encoder 1280x720: CUDA frames=0 I420 bytes accepted=[1-9][0-9]*" "$native"
        grep -E "NVENC input $encoder 640x360: CUDA frames=[1-9][0-9]+ I420 bytes accepted=0" "$native"
        grep -E 'CUDA capture totals: .*sink=0 inspection=0 scale=0 general=[1-9][0-9]*' "$native"
    done
    exit 0
fi
for codec in H264 H265; do
    case $codec in
        H264) hardware=h264_nvenc; software=libx264 ;;
        H265) hardware=hevc_nvenc; software=libx265 ;;
    esac
    ELECTRON_RUN_AS_NODE=1 VESKTOP_MEDIA_ENCODER=nvenc VESKTOP_MEDIA_ENCODER_TIMING=1 \
        timeout 30 "$electron" "$root/tools/fake-sfu.js" "$work/vesktop_media.node" --seconds 4 --video "$codec" \
        > "$work/run.log" 2>&1 || { cat "$work/run.log"; exit 1; }
    cat "$work/run.log"
    log=$(sed -n 's/^.*native logs in //p' "$work/run.log" | tail -n 1)
    grep "encoder fallback: $hardware -> $software" "$log/vesktop_media.log"
    grep -E "encoder timing $hardware: submitted=[1-9][0-9]* " "$log/vesktop_media.log"
    grep -E "encoder timing $software: submitted=[1-9][0-9]* packets=[1-9][0-9]* " "$log/vesktop_media.log"
    grep "outbound video:.*\"codec\":\"$codec\",\"encoder\":\"FFmpeg $software\"" "$work/run.log"
    # NVENC produces at most 15 frames before the fault. Require continued decoding.
    grep -E 'video sink: \{"frames":([2-9][0-9]|[1-9][0-9]{2,}),' "$work/run.log"

    # The existing payload type stays unchanged, and exactly one callback names the codec.
    ELECTRON_RUN_AS_NODE=1 VESKTOP_MEDIA_ENCODER=nvenc VESKTOP_MEDIA_TEST_ENCODER_EXHAUST=1 \
        timeout 30 "$electron" "$root/tools/fake-sfu.js" "$work/vesktop_media.node" --seconds 4 --video "$codec" \
        --expect-encoder-exhaustion > "$work/exhaust.log" 2>&1 || { cat "$work/exhaust.log"; exit 1; }
    grep -F "encoder fallback callbacks: [\"$codec\"]" "$work/exhaust.log"
done

# Fail only the 1280-wide simulcast encoder. Both SSRCs must continue and the
# lower layer must still use NVENC.
ELECTRON_RUN_AS_NODE=1 VESKTOP_MEDIA_ENCODER=nvenc VESKTOP_MEDIA_TEST_ENCODER_FAULT_WIDTH=1280 \
    timeout 30 "$electron" "$root/tools/fake-sfu.js" "$work/vesktop_media.node" --seconds 4 --video H264 \
    --golive-camera --layers 2 --require-live-layers --video-bitrate 1000000 \
    > "$work/layers.log" 2>&1 || { cat "$work/layers.log"; exit 1; }
grep -E 'outbound video:.*SimulcastEncoderAdapter \((FFmpeg h264_nvenc, FFmpeg libx264|FFmpeg libx264, FFmpeg h264_nvenc)\)' "$work/layers.log"
grep -E 'outbound layers:.*"width":1280.*"width":640' "$work/layers.log"
node -e '
    const line = require("node:fs").readFileSync(process.argv[1], "utf8").split("\n").find(line => line.includes(" outbound layers: "));
    const [upper, lower] = JSON.parse(line.split(" outbound layers: ")[1]);
    if (upper.markers < 20 || lower.markers < 20) process.exit(1);
' "$work/layers.log"

# A transient rejected input must not be counted as an accepted frame or
# force a lasting fallback. Continue on NVENC and verify the emitted queue stats.
ELECTRON_RUN_AS_NODE=1 VESKTOP_MEDIA_ENCODER=nvenc VESKTOP_MEDIA_ENCODER_TIMING=1 VESKTOP_MEDIA_TEST_ENCODER_EAGAIN=1 \
    timeout 30 "$electron" "$root/tools/fake-sfu.js" "$work/vesktop_media.node" --seconds 4 --video H264 \
    > "$work/again.log" 2>&1 || { cat "$work/again.log"; exit 1; }
log=$(sed -n 's/^.*native logs in //p' "$work/again.log" | tail -n 1)
grep -E 'encoder timing h264_nvenc:.*sendAgain=1 pendingPeak=[1-9][0-9]* pendingAtClose=0 metadataEvictions=0' "$log/vesktop_media.log"
grep 'outbound video:.*"codec":"H264","encoder":"FFmpeg h264_nvenc"' "$work/again.log"
grep -E 'video sink: \{"frames":([2-9][0-9]|[1-9][0-9]{2,}),' "$work/again.log"

# A permanently stalled send/receive pair must recover without changing the codec.
ELECTRON_RUN_AS_NODE=1 VESKTOP_MEDIA_ENCODER=nvenc VESKTOP_MEDIA_ENCODER_TIMING=1 VESKTOP_MEDIA_TEST_ENCODER_STALL=1 \
    timeout 30 "$electron" "$root/tools/fake-sfu.js" "$work/vesktop_media.node" --seconds 4 --video H264 \
    > "$work/stall.log" 2>&1 || { cat "$work/stall.log"; exit 1; }
log=$(sed -n 's/^.*native logs in //p' "$work/stall.log" | tail -n 1)
grep -F 'h264_nvenc: no progress after 8 rejected input frames' "$log/vesktop_media.log"
grep -E 'encoder timing h264_nvenc:.*sendAgain=8' "$log/vesktop_media.log"
grep 'outbound video:.*"codec":"H264","encoder":"FFmpeg libx264"' "$work/stall.log"
grep -E 'video sink: \{"frames":([2-9][0-9]|[1-9][0-9]{2,}),' "$work/stall.log"
