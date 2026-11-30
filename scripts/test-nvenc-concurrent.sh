#!/bin/bash
# Linux integration test with one PipeWire screen stream and one camera stream.
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
module=$(realpath "${1:-build/out/vesktop_media.node}")
seconds=${2:-180}
electron=${ELECTRON:-../../node_modules/electron/dist/electron}
electron=$(realpath "$electron")
[[ $seconds =~ ^[1-9][0-9]*$ ]] && ((seconds >= 10))
test -f "$module"
test -x "$electron"
nvidia-smi -L
mkdir -p build
work=$(mktemp -d "$root/build/nvenc-concurrent.XXXXXX")
echo "Logs: $work"
pids=()
cleanup() {
    if (("${#pids[@]}")); then
        kill "${pids[@]}" 2>/dev/null || true
        wait "${pids[@]}" 2>/dev/null || true
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

name="vesktop-nvenc-concurrent-$$"
cd "$work"
gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! \
    video/x-raw,format=BGRx,width=1920,height=1080,framerate=30/1 ! \
    pipewiresink mode=provide "stream-properties=properties,node.name=$name,media.class=Video/Source" \
    > pipewire.log 2>&1 &
pids+=("$!")
for ((attempt=0; attempt<40; attempt++)); do
    node_id=$(pw-dump | node -e '
        const nodes = JSON.parse(require("node:fs").readFileSync(0, "utf8"));
        const source = nodes.find(node => node.info?.props?.["node.name"] === process.argv[1]);
        if (source) console.log(source.id);
    ' "$name")
    [[ -n $node_id ]] && break
    sleep 0.25
done
[[ -n $node_id ]]
mkdir H264 H265
export ELECTRON_RUN_AS_NODE=1 VESKTOP_MEDIA_ENCODER=nvenc VESKTOP_MEDIA_ENCODER_TIMING=1 VESKTOP_MEDIA_DECODER=software
(
    cd H265
    exec "$electron" "$root/tools/fake-sfu.js" "$module" \
        --seconds "$((seconds + 3))" --video H265 --golive-camera --require-continuous-video
) > H265.log 2>&1 &
hevc=$!
pids+=("$hevc")
(
    cd H264
    export VESKTOP_MEDIA_TEST_RESIZE_SCREEN=1 VESKTOP_MEDIA_TEST_SCREEN_1080P=1
    exec "$electron" "$root/tools/fake-sfu.js" "$module" \
        --seconds "$seconds" --video H264 --screen "$node_id" --require-continuous-video
) > H264.log 2>&1 &
avc=$!
pids+=("$avc")

deadline=$((SECONDS + seconds + 20))
while kill -0 "$avc" 2>/dev/null || kill -0 "$hevc" 2>/dev/null; do
    if ((SECONDS >= deadline)); then
        echo "Timed out waiting for the two fake SFU sessions" >&2
        exit 1
    fi
    {
        date -Is
        for pid in "$avc" "$hevc"; do
            if [[ -d /proc/$pid/fd ]]; then
                ps -p "$pid" -o pid=,rss=,etime= || true
                printf '%s fd %s\n' "$pid" "$(ls "/proc/$pid/fd" 2>/dev/null | wc -l || true)"
            fi
        done
        nvidia-smi --query-compute-apps=pid,used_memory --format=csv,noheader |
            awk -F, -v avc="$avc" -v hevc="$hevc" '$1 == avc || $1 == hevc'
    } >> resources.log
    sleep 2
done
avc_status=0
hevc_status=0
wait "$avc" || avc_status=$?
wait "$hevc" || hevc_status=$?
pids=("${pids[0]}")
if ((avc_status || hevc_status)); then
    printf "Fake SFU exit status: H264=%s H265=%s\n" "$avc_status" "$hevc_status" >&2
    exit 1
fi

for codec in H264 H265; do
    case $codec in H264) encoder=h264_nvenc ;; H265) encoder=hevc_nvenc ;; esac
    grep -F "\"encoder\":\"FFmpeg $encoder\"" "$codec.log"
    grep 'outbound continuity:' "$codec.log"
    native=$(sed -n 's/.*native logs in //p' "$codec.log" | tail -n 1)
    grep "encoder timing $encoder:" "$native/vesktop_media.log" > "$codec.timing"
done
grep 'screen size sequence:.*"1920x1080".*"1280x720"' H264.log
