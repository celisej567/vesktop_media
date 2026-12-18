#!/bin/sh
# Acceptance test: tools/fake-sfu.js against build/out/vesktop_media.node,
# once speaking (every packet must decrypt, the reflected audio must be received), once silent, and
# receiving video in each codec decoded by an FFmpeg.
set -e
cd "$(dirname "$0")/.."
ELECTRON=${ELECTRON:-../../node_modules/electron/dist/electron}
MODULE=${1:-build/out/vesktop_media.node}
# absolute: the cases run from a temporary directory
case $ELECTRON in /*) ;; *) ELECTRON=$PWD/$ELECTRON ;; esac
case $MODULE in /*) ;; *) MODULE=$PWD/$MODULE ;; esac
[ -x "$ELECTRON" ] || { echo "Electron not found at $ELECTRON (set ELECTRON=/path/to/electron)"; exit 1; }
WORK=$(mktemp -d)
SINK=
GST=
# (a gst already gone is no failure: under set -e a failing kill here would become the script's status)
trap 'rm -rf "$WORK"; [ -n "$SINK" ] && pactl unload-module "$SINK"; [ -z "$GST" ] || kill $GST 2> /dev/null || true' EXIT
# check <grep pattern> <fake-sfu args>: prints the matching lines, fails when fake-sfu reports a failure
check() {
    pattern=$1
    shift
    status=0
    (cd "$WORK" && ELECTRON_RUN_AS_NODE=1 timeout 60 "$ELECTRON" "$OLDPWD/tools/fake-sfu.js" "$MODULE" "$@") > "$WORK/out" 2>&1 || status=$?
    grep -E "$pattern" "$WORK/out" || true
    [ $status -eq 0 ] || { echo "FAILED ($*), full output:"; cat "$WORK/out"; exit 1; }
}
# everything the module needs from outside comes from the host (Node-API) or libc; optional libraries are
# loaded at runtime. An undefined symbol here would only fail when that code path runs
echo "== undefined symbols"
UNDEF=$(nm -D --undefined-only "$MODULE" | awk '$1 == "U" {print $2}' | grep -v -E '^(napi_|node_api_)|@GLIBC|^X(OpenDisplay|CloseDisplay|QueryKeymap)$|^_ITM_|^__gmon_start__$|^_Jv_' || true)
if [ -n "$UNDEF" ]; then echo "unexpected undefined symbols:"; echo "$UNDEF"; exit 1; fi
echo "== noise models (RNNoise by default, DeepFilterNet, Standard = libwebrtc's suppression)"
mkdir -p "$WORK/noise"
VESKTOP_MEDIA_FAKE_MIC=speech ELECTRON_RUN_AS_NODE=1 timeout 60 "$ELECTRON" tools/noise-models.js "$MODULE" "$WORK/noise" || { echo "FAILED (noise models)"; exit 1; }
echo "== noise models with a 44.1 kHz microphone (Windows records at the device's rate)"
mkdir -p "$WORK/noise44"
VESKTOP_MEDIA_FAKE_MIC=speech VESKTOP_MEDIA_FAKE_MIC_RATE=44100 ELECTRON_RUN_AS_NODE=1 timeout 60 "$ELECTRON" tools/noise-models.js "$MODULE" "$WORK/noise44" || { echo "FAILED (noise models at 44.1 kHz)"; exit 1; }
echo "== exit with a connection that was not destroyed (Node's teardown finalizes it; once aborted the renderer on restart)"
mkdir -p "$WORK/exit"
ELECTRON_RUN_AS_NODE=1 timeout 20 "$ELECTRON" tools/exit-with-connection.js "$MODULE" "$WORK/exit" > /dev/null 2>&1 || { echo "FAILED (exit with a connection)"; exit 1; }
echo "== two environments in one process: the callbacks of one go on after the other one ended (a page loaded again)"
mkdir -p "$WORK/two"
ELECTRON_RUN_AS_NODE=1 timeout 30 "$ELECTRON" tools/two-environments.js "$MODULE" "$WORK/two" > /dev/null 2>&1 || { echo "FAILED (two environments)"; exit 1; }
echo "== a crash writes its signal and call stack to the log, then goes on to the default action"
mkdir -p "$WORK/crash"
status=0
(ulimit -c 0; VESKTOP_MEDIA_TEST_CRASH=1 ELECTRON_RUN_AS_NODE=1 exec timeout 20 "$ELECTRON" tools/crash.js "$MODULE" "$WORK/crash") > /dev/null 2>&1 || status=$?  # no core dump
grep -E "\[crash\]" "$WORK/crash/vesktop_media.log" | head -4
[ $status -eq 139 ] && grep -q "\[crash\] SIGSEGV" "$WORK/crash/vesktop_media.log" && grep -q "\[crash\]   #1 " "$WORK/crash/vesktop_media.log" ||
    { echo "FAILED (crash handler, exit $status)"; exit 1; }
echo "== speaking"
check "onConnect|inbound|summary" --seconds 4
# the reflected audio (user 222) must be reported as speaking: Discord's client shows who speaks from that callback
grep -q 'speaking \["222",1' "$WORK/out" || { echo "FAILED: no speaking callback for the remote user"; exit 1; }
# the keepalive answer (0x1337f00d, as Discord's servers send it) must reach the ping callback: Discord shows the ping from it
grep -q 'ping callback \[' "$WORK/out" || { echo "FAILED: no ping callback"; exit 1; }
echo "== silent (expect 10 Opus silence frames, then nothing)"
check "summary" --seconds 3 --vad 0
echo "== DAVE turned off by a transition (once deadlocked the JS thread)"
check "dave|secure frames|summary" --seconds 2 --dave-reset
# video receive: a test clip as a remote camera must come out of the video sink (needs the ffmpeg CLI to
# encode the clips; H.265 also needs a system libavcodec with HEVC, Electron's libffmpeg has none)
if command -v ffmpeg > /dev/null; then
    check "inbound video|video sink|summary" --seconds 3 --recv-video VP8 --stream-sync
    for codec in VP8 H264 H265; do
        echo "== receive $codec video"
        check "inbound video|video sink" --seconds 3 --recv-video $codec
    done
    echo "== receive H264 into the environment's RGBA image allocator"
    VESKTOP_MEDIA_DECODER=software check "inbound video|video sink|verified red" --seconds 3 --recv-video H264 --verify-red
    echo "== receive H264 video as packed I420"
    VESKTOP_MEDIA_TEST_I420=1 check "inbound video|video sink" --seconds 3 --recv-video H264
    if ffmpeg -hide_banner -h encoder=libx264 2>&1 | grep -q 'yuv420p10le'; then
        echo "== receive H264 High 10 downconverted to packed I420"
        VESKTOP_MEDIA_DECODER=hardware VESKTOP_MEDIA_TEST_HIGH10=1 VESKTOP_MEDIA_TEST_I420=1 \
            check "inbound video|video sink" --seconds 3 --recv-video H264
    fi
    echo "== receive H264 with planar format negotiation"
    VESKTOP_MEDIA_DECODER=software VESKTOP_MEDIA_TEST_PACKED_FORMAT=I420 \
        check "inbound video|video sink|packed video|verified red" --seconds 3 --recv-video H264 --verify-red
    for codec in H264 H265; do
        echo "== receive $codec after VA-API device initialization fails"
        VESKTOP_MEDIA_DECODER=vaapi VESKTOP_MEDIA_DECODER_DEVICE="$WORK/missing-render-node" \
            VESKTOP_MEDIA_TEST_PACKED_FORMAT=I420 VESKTOP_MEDIA_TEST_READBACK=none \
            check "inbound video|packed video|verified red|decoder capability" --seconds 3 --recv-video "$codec" --verify-red
    done
    echo "== auto keeps decoding in software when its selected hardware device fails"
    VESKTOP_MEDIA_DECODER=auto VESKTOP_MEDIA_DECODER_DEVICE="$WORK/missing-render-node" \
        VESKTOP_MEDIA_TEST_PACKED_FORMAT=I420 VESKTOP_MEDIA_TEST_READBACK=none \
        check "inbound video|second video sink|verified red" --seconds 4 --recv-video H264 \
        --multi-receive --second-size 1920x1080 --verify-red
    grep -q 'second video sink:.*"decoder":"FFmpeg"' "$WORK/out"
    native=$(sed -n 's/.*native logs in //p' "$WORK/out" | tail -n 1)
    test "$(grep -Fc "decoder h264/vaapi: device $WORK/missing-render-node unavailable" "$native/vesktop_media.log")" = 1
    if [ "${VV_TEST_NV12:-0}" = 1 ]; then
        for codec in H264 H265; do
            case "$codec" in
                H264) profile=578 ;; # FFmpeg constrained baseline
                H265) profile=1 ;;   # HEVC Main
            esac
            echo "== receive $codec in hardware and deliver NV12 directly"
            VESKTOP_MEDIA_DECODER="${VESKTOP_MEDIA_DECODER:-hardware}" VESKTOP_MEDIA_TEST_PACKED_FORMAT=NV12 \
                VESKTOP_MEDIA_TEST_READBACK=nv12 VESKTOP_MEDIA_TEST_PROFILE="$profile" \
                check "inbound video|video sink|packed video|verified red|decoder capability" --seconds 3 --recv-video "$codec" --verify-red
            echo "== receive $codec in hardware and convert NV12 for the I420-only sink"
            VESKTOP_MEDIA_DECODER="${VESKTOP_MEDIA_DECODER:-hardware}" VESKTOP_MEDIA_TEST_I420=1 \
                VESKTOP_MEDIA_TEST_READBACK=nv12 VESKTOP_MEDIA_TEST_PROFILE="$profile" \
                check "inbound video|video sink|verified red|decoder capability" --seconds 3 --recv-video "$codec" --verify-red
        done
        echo "== apply an independent decoder preference to one incoming stream"
        VESKTOP_MEDIA_DECODER=software VESKTOP_MEDIA_TEST_PACKED_FORMAT=I420 \
            VESKTOP_MEDIA_TEST_PACKED_FORMAT_SECOND=I420,NV12 \
            VESKTOP_MEDIA_TEST_DECODER_PREFERENCES='{"7100":{"backend":"hardware"}}' \
            VESKTOP_MEDIA_TEST_SWITCH_DECODER_PREFERENCES='{}' \
            check "second video sink|decoder preference switch" --seconds 5 --recv-video H264 --multi-receive --verify-red
        grep -q 'second video sink:.*"decoder":"FFmpeg"' "$WORK/out"
        native=$(sed -n 's/.*native logs in //p' "$WORK/out" | tail -n 1)
        grep -q 'decoder h264/.*: first GPU frame downloaded' "$native/vesktop_media.log"
        test "$(grep -c 'video receive stream for 222 ssrc 7000' "$native/vesktop_media.log")" = 1
        test "$(grep -c 'video receive stream for 333 ssrc 7100 destroyed' "$native/vesktop_media.log")" = 1
        echo "== concurrent hardware decoders share their GPU device context"
        VESKTOP_MEDIA_DECODER=hardware VESKTOP_MEDIA_TEST_PACKED_FORMAT=NV12 \
            check "inbound video|second video sink" --seconds 4 --recv-video H264 --multi-receive --verify-red
        native=$(sed -n 's/.*native logs in //p' "$WORK/out" | tail -n 1)
        test "$(grep -c 'decoder device pool: created' "$native/vesktop_media.log")" = 1
        test "$(grep -c 'decoder device pool: reused' "$native/vesktop_media.log")" = 1
        echo "== observe both modes after H264 hardware resolution change"
        VESKTOP_MEDIA_DECODER="${VESKTOP_MEDIA_DECODER:-hardware}" VESKTOP_MEDIA_TEST_PACKED_FORMAT=NV12 \
            VESKTOP_MEDIA_TEST_READBACK=nv12 VESKTOP_MEDIA_TEST_PROFILE=578 \
            check "inbound video|packed layouts|decoder capability" --seconds 5 --recv-video H264 --resize-receive
        echo "== observe HEVC Main 10 and 10-bit hardware readback"
        VESKTOP_MEDIA_DECODER="${VESKTOP_MEDIA_DECODER:-hardware}" VESKTOP_MEDIA_TEST_HIGH10=1 \
            VESKTOP_MEDIA_TEST_PACKED_FORMAT=I420 VESKTOP_MEDIA_TEST_READBACK=p010le VESKTOP_MEDIA_TEST_PROFILE=2 \
            check "inbound video|packed video|verified red|decoder capability" --seconds 3 --recv-video H265 --verify-red
        echo "== auto keeps a 720p/15 fps stream on software"
        VESKTOP_MEDIA_DECODER=auto VESKTOP_MEDIA_TEST_I420=1 \
            check "inbound video|video sink" --seconds 3 --recv-video H264 --multi-receive --second-size 1280x720
        grep -q 'second video sink:.*"decoder":"FFmpeg"' "$WORK/out"
        echo "== auto keeps a 720p/30 fps stream on software"
        VESKTOP_MEDIA_DECODER=auto VESKTOP_MEDIA_TEST_I420=1 \
            check "inbound video|video sink" --seconds 4 --recv-video H264 --multi-receive --second-size 1280x720 --receive-fps 30
        grep -q 'second video sink:.*"decoder":"FFmpeg"' "$WORK/out"
        echo "== auto ignores one short keyframe interval on a 720p/30 fps stream"
        VESKTOP_MEDIA_DECODER=auto VESKTOP_MEDIA_TEST_I420=1 VESKTOP_MEDIA_TEST_JITTER_KEYFRAME=1 \
            check "second video sink|shortened keyframe RTP interval" --seconds 4 --recv-video H264 --multi-receive --second-size 1280x720 --receive-fps 30
        grep -q 'shortened keyframe RTP interval: 1500' "$WORK/out"
        grep -q 'second video sink:.*"decoder":"FFmpeg"' "$WORK/out"
        echo "== auto can switch a 720p/60 fps stream to hardware"
        VESKTOP_MEDIA_DECODER=auto VESKTOP_MEDIA_TEST_I420=1 \
            check "inbound video|video sink" --seconds 4 --recv-video H264 --multi-receive --second-size 1280x720 --receive-fps 60
        grep -Eq 'second video sink:.*"decoder":"FFmpeg (cuda|vaapi)"' "$WORK/out"
    fi
    echo "== receive two independent H264 streams"
    VESKTOP_MEDIA_TEST_I420=1 check "inbound video|video sink" --seconds 4 --recv-video H264 --multi-receive
    echo "== track receiver backpressure independently for two H264 streams"
    VESKTOP_MEDIA_DECODER=software VESKTOP_MEDIA_TEST_I420=1 VESKTOP_MEDIA_SINK_TIMING=1 \
        check "video sink|sink drops|sink timing" --seconds 4 --recv-video H264 --multi-receive --hold-sink-credit
    echo "== change H264 resolution without changing the RTP stream"
    VESKTOP_MEDIA_DECODER=software VESKTOP_MEDIA_TEST_PACKED_FORMAT=I420 \
        check "inbound video|video sink|packed layouts" --seconds 5 --recv-video H264 --resize-receive
    echo "== receive H264 video joined mid-stream (needs a PLI for the key frame)"
    check "summary|video sink" --seconds 4 --recv-video H264 --late-join
else
    echo "== video receive skipped (no ffmpeg CLI)"
fi
# video send: our fake camera, sent back as user 222's camera, must be decoded again
echo "== send camera video (VP8, looped back)"
check "outbound video|video sink" --seconds 3 --video VP8
echo "== send camera video the way a real call does: layer reported active, encoder idle until viewers ask"
check "late wants|viewers want|outbound video|video sink" --seconds 4 --video VP8 --wants-late
echo "== same, with the layer created inactive by JS (as Discord does)"
check "late wants|viewers want|outbound video|video sink" --seconds 4 --video VP8 --wants-late --js-inactive
echo "== send camera video with 2 simulcast layers (lower layer looped back)"
check "outbound video|video sink" --seconds 3 --video VP8 --layers 2
echo "== the selected camera changed during a call: the call sends the new one at once (not when something else changes its video)"
check "camera switch|outbound video|video sink" --seconds 4 --video VP8 --switch-camera
echo "== video codec changed during the call: the recreated stream starts its layers again"
check "codec switch|outbound video" --seconds 4 --video VP8 --switch-codec
echo "== encoder tuning (preset, AQ, buffer): H.264 opens with it, and reopens without it mid-stream and goes on"
VESKTOP_MEDIA_ENCODER=software check "tuning|outbound video" --seconds 4 --video H264 --tuning quality,on,1500
echo "== Go Live with a device (setGoLiveDevices, fake camera)"
check "outbound video|video sink" --seconds 3 --video VP8 --golive-camera

# soundshare: a tone played by paplay into a temporary null sink (nothing audible), shared by its pid.
# Opt-in (VV_TEST_AUDIO=1): adding a sink changes the user's audio graph, and the default output or
# Easy Effects may follow it and lose the real device
if [ "$VV_TEST_AUDIO" = 1 ] && command -v pactl > /dev/null && command -v paplay > /dev/null && command -v python3 > /dev/null; then
    echo "== Go Live audio (soundshare of one process)"
    python3 -c 'import math,struct,wave
w=wave.open("'"$WORK"'/tone.wav","wb");w.setnchannels(2);w.setsampwidth(2);w.setframerate(48000)
w.writeframes(b"".join(struct.pack("<hh",int(8000*math.sin(i*2*math.pi*440/48000)),int(8000*math.sin(i*2*math.pi*440/48000))) for i in range(48000*12)))'
    SINK=$(pactl load-module module-null-sink sink_name=vesktop_media_test sink_properties=device.description=vesktop-voice-test)
    paplay --device=vesktop_media_test "$WORK/tone.wav" &
    PLAY=$!
    sleep 0.5
    status=0
    check "soundshare|inbound from" --seconds 3 --video VP8 --golive-camera --soundshare "$PLAY" || status=1
    kill $PLAY 2> /dev/null || true
    pactl unload-module "$SINK"
    SINK=
    [ $status -eq 0 ] || exit 1
else
    echo "== Go Live audio skipped (VV_TEST_AUDIO=1 to run it; it adds a temporary PulseAudio sink)"
fi

# Go Live from a GStreamer test pattern node instead of the portal (needs gst-launch-1.0 + pipewiresink)
if command -v gst-launch-1.0 > /dev/null && command -v pw-dump > /dev/null && gst-inspect-1.0 pipewiresink > /dev/null 2>&1; then
    echo "== Go Live from a PipeWire node (1920x1080 BGRx, "Source" resolution: no size, sink wants 0)"
    gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! video/x-raw,format=BGRx,width=1920,height=1080,framerate=30/1 ! \
        pipewiresink mode=provide stream-properties="properties,node.name=vesktop-voice-test,media.class=Video/Source" > /dev/null 2>&1 &
    GST=$!
    sleep 2
    NODE=$(pw-dump | node -e 'let s="";process.stdin.on("data",d=>s+=d).on("end",()=>{const n=JSON.parse(s).find(o=>o.info?.props?.["node.name"]==="vesktop-voice-test");console.log(n?.id??"")})')
    status=0
    [ -n "$NODE" ] && check "outbound video|video sink" --seconds 3 --video VP8 --screen "$NODE" || status=1
    if [ "$status" -eq 0 ] && [ "${VV_TEST_PIPEWIRE_FALLBACK:-0}" = 1 ]; then
        echo "== recover PipeWire capture after a bad DMA-BUF descriptor (x86-64 glibc)"
        ${CC:-cc} -Wall -Wextra -shared -fPIC $(pkg-config --cflags libpipewire-0.3) \
            tools/pipewire-fault.c -o "$WORK/pipewire-fault.so" -ldl
        LD_PRELOAD="$WORK/pipewire-fault.so" check "outbound video|video sink|returned original buffer" \
            --seconds 4 --video VP8 --screen "$NODE"
        grep -q 'returned original buffer before renegotiation' "$WORK/out"
        node -e 'const out = require("node:fs").readFileSync(process.argv[1], "utf8");
            const line = out.match(/video sink: (\{[^\n]+\})/);
            if (!line || JSON.parse(line[1]).frames < 60) process.exit(1);' "$WORK/out"
        log=$(sed -n 's/.*native logs in //p' "$WORK/out" | tail -1)
        [ "$(grep -c 'DMA-BUF disabled for this capture (invalid plane descriptor)' "$log/vesktop_media.log")" = 1 ]
        echo "== end PipeWire capture when shared memory does not resume"
        kill "$GST"
        gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! video/x-raw,format=BGRx,width=640,height=480,framerate=30/1 ! \
            pipewiresink mode=provide stream-properties="properties,node.name=vesktop-voice-stall-test,media.class=Video/Source" > /dev/null 2>&1 &
        GST=$!
        sleep 2
        NODE=$(pw-dump | node -e 'let s="";process.stdin.on("data",d=>s+=d).on("end",()=>{const n=JSON.parse(s).find(o=>o.info?.props?.["node.name"]==="vesktop-voice-stall-test");console.log(n?.id??"")})')
        [ -n "$NODE" ] || exit 1
        VV_TEST_PIPEWIRE_STALL=1 LD_PRELOAD="$WORK/pipewire-fault.so" check "desktop source ended|returned original buffer" \
            --seconds 5 --video VP8 --screen "$NODE" --expect-source-end
        log=$(sed -n 's/.*native logs in //p' "$WORK/out" | tail -1)
        [ "$(grep -c 'shared-memory capture did not resume after DMA-BUF failure' "$log/vesktop_media.log")" = 1 ]
    fi
    kill $GST
    GST=
    [ $status -eq 0 ] || exit 1
    echo "== Go Live source closed mid-stream (window closed): the stream must end, not freeze"
    gst-launch-1.0 -q videotestsrc is-live=true pattern=ball ! video/x-raw,format=BGRx,width=1920,height=1080,framerate=30/1 ! \
        pipewiresink mode=provide stream-properties="properties,node.name=vesktop-voice-test2,media.class=Video/Source" > /dev/null 2>&1 &
    GST=$!
    sleep 2
    NODE=$(pw-dump | node -e 'let s="";process.stdin.on("data",d=>s+=d).on("end",()=>{const n=JSON.parse(s).find(o=>o.info?.props?.["node.name"]==="vesktop-voice-test2");console.log(n?.id??"")})')
    (sleep 1.5; kill $GST) &
    [ -n "$NODE" ] && check "desktop source ended|capture ended" --seconds 3 --video VP8 --screen "$NODE" --expect-source-end || exit 1
else
    echo "== Go Live skipped (no gst-launch-1.0 / pipewiresink / pw-dump)"
fi
echo "== ok"
