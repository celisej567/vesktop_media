#!/bin/sh
# Linux: feed synthetic CUDA NV12 frames through the normal WebRTC send path.
set -eu
cd "$(dirname "$0")/.."
root=$PWD
module=$(realpath "${1:-build/out/vesktop_media.node}")
switching=${2:-}
electron=$(realpath "${ELECTRON:-../../node_modules/electron/dist/electron}")
mkdir -p "$root/build"
work=$(mktemp -d "$root/build/cuda-simulcast.XXXXXX")
echo "Logs: $work"
cd "$work"
for codec in H264 H265; do
    case "$codec" in H264) encoder=h264_nvenc ;; H265) encoder=hevc_nvenc ;; esac
    log="$codec.log"
    if ! VESKTOP_MEDIA_CUDA_CAPTURE=1 VESKTOP_MEDIA_TEST_CUDA_CAMERA=1 VESKTOP_MEDIA_ENCODER=nvenc \
        VESKTOP_MEDIA_DECODER=software VESKTOP_MEDIA_ENCODER_TIMING=1 ELECTRON_RUN_AS_NODE=1 \
        timeout 25 "$electron" "$root/tools/fake-sfu.js" "$module" --seconds 5 --video "$codec" \
        --golive-camera --layers 2 --require-live-layers --video-bitrate 1000000 $switching > "$log" 2>&1; then
        cat "$log"
        exit 1
    fi
    native=$(sed -n 's/.*native logs in //p' "$log" | tail -n 1)
    cp "$native/vesktop_media.log" "$codec.native.log"
    grep 'outbound layers:' "$log"
    if [ "$switching" = "--switch-capture-pipeline" ]; then
        for size in 1280x720 640x360; do
            awk -v encoder="$encoder" -v size="$size" '
                index($0, "NVENC input " encoder " " size ":") {
                    if (phase == 0 && /CUDA frames=[1-9][0-9]* I420 bytes accepted=0/) phase = 1
                    else if (phase == 1 && /CUDA frames=0 I420 bytes accepted=[1-9]/) phase = 2
                    else if (phase == 2 && /CUDA frames=[1-9][0-9]* I420 bytes accepted=0/) phase = 3
                }
                END { exit phase != 3 }
            ' "$codec.native.log"
        done
        continue
    fi
    for size in 1280x720 640x360; do
        grep -E "NVENC input $encoder $size: CUDA frames=[1-9][0-9]+ I420 bytes accepted=0" "$codec.native.log"
    done
    grep -E 'CUDA capture totals: frames=[1-9][0-9]+ scaled=[1-9][0-9]+ I420 readbacks=0 requested readback bytes=0' "$codec.native.log"
    if grep -Eq 'NVENC input .*I420 bytes accepted=[1-9]' "$codec.native.log"; then
        echo "Unexpected CPU video input to NVENC" >&2
        exit 1
    fi
done
