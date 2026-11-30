#!/bin/bash
set -eu
# Run with dbus-run-session so WirePlumber also sees a private D-Bus instance.
cd "$(dirname "$0")/.."
addonRoot=$PWD
root=$(cd ../.. && pwd)
mkdir -p build
d=$(mktemp -d "$addonRoot/build/isolated-soundshare.XXXXXX")
echo "Logs: $d"
sandbox=$(mktemp -d)
export XDG_RUNTIME_DIR="$sandbox" PIPEWIRE_RUNTIME_DIR="$sandbox" XDG_STATE_HOME="$sandbox/state"
export PULSE_RUNTIME_PATH="$sandbox/pulse" PULSE_SERVER="unix:$sandbox/pulse/native"
mkdir -p "$PULSE_RUNTIME_PATH" "$XDG_STATE_HOME"
pids=()
cleanup() {
    if ((${#pids[@]})); then
        kill "${pids[@]}" 2>/dev/null || true
        wait "${pids[@]}" 2>/dev/null || true
    fi
    rm -rf "$sandbox"
}
trap cleanup EXIT
pipewire > "$d/isolated-pipewire.log" 2>&1 &
pids+=("$!")
wireplumber --profile=policy > "$d/isolated-wireplumber.log" 2>&1 &
pids+=("$!")
pipewire-pulse > "$d/isolated-pulse.log" 2>&1 &
pids+=("$!")
for ((i=0; i<30; i++)); do
    if pactl info >/dev/null 2>&1; then break; fi
    sleep .2
done
pactl info | grep "Server String: $PULSE_SERVER"
pactl load-module module-null-sink sink_name=vesktop_isolated_test > /dev/null
python - "$sandbox/tone.wav" <<'PY'
import math,struct,sys,wave
with wave.open(sys.argv[1],"wb") as out:
    out.setparams((2,2,48000,0,"NONE","not compressed"))
    out.writeframes(b"".join(struct.pack("<hh", *(int(8000*math.sin(i*2*math.pi*440/48000)),)*2) for i in range(48000*12)))
PY
bash -c '
  paplay --device=vesktop_isolated_test "$1" &
  first=$!
  paplay --device=vesktop_isolated_test "$1" &
  second=$!
  trap "kill $first $second 2>/dev/null || true" EXIT
  wait
' bash "$sandbox/tone.wav" > "$d/isolated-paplay.log" 2>&1 &
player=$!
pids+=("$player")
sleep .5
cd "$sandbox"
ELECTRON_RUN_AS_NODE=1 timeout 20 "$root/node_modules/electron/dist/electron" "$root/packages/vesktop_media/tools/fake-sfu.js" "$root/packages/vesktop_media/build/out/vesktop_media.node" --seconds 4 --video VP8 --golive-camera --soundshare "$player" > "$d/isolated-soundshare-drop.log" 2>&1 &
client=$!
pids+=("$client")
for ((i=0; i<20; i++)); do
    topology=$(pactl -f json list source-outputs)
    if [ "$(jq '[.[] | select(.properties["media.name"] == "Go Live audio")] | length' <<< "$topology")" -eq 2 ]; then break; fi
    sleep .1
done
jq -er '[.[] | select(.properties["media.name"] == "Go Live audio")] | select(length == 2) | .[0].properties["object.id"]' <<< "$topology" > "$d/isolated-monitor-id"
pw-cli destroy "$(cat "$d/isolated-monitor-id")"
sleep .25
pactl -f json list source-outputs | jq -e '[.[] | select(.properties["media.name"] == "Go Live audio")] | length == 1'
wait "$client"
grep -E 'soundshare:|soundshare attached' "$d/isolated-soundshare-drop.log"
native=$(sed -n 's/.*native logs in //p' "$d/isolated-soundshare-drop.log" | tail -1)
cp "$native/vesktop_media.log" "$d/isolated-soundshare-drop.native.log"
grep -E 'soundshare: stream [0-9]+ failed:' "$d/isolated-soundshare-drop.native.log"
