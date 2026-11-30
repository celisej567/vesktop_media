#!/bin/sh
# Optional Linux experiment. Requires an RTX 2080 and the CUDA toolkit.
set -eu
cd "$(dirname "$0")/.."
root=$PWD
toolkit=${CUDA_TOOLKIT_ROOT:-/opt/cuda}
prefix="$root/third_party/ffmpeg/prefix"
mkdir -p "$root/build"
work=$(mktemp -d "$root/build/cuda-egl-nvenc.XXXXXX")
echo "Logs: $work"
if [ "${1:-}" = --scale-quality ]; then
    ${CC:-cc} -Wall -Wextra -I"$prefix/include" tools/cuda-scale-quality.c \
        "$prefix/lib/libvesktop_ffmpeg.so" -Wl,-rpath,"$prefix/lib" -o "$work/scale-quality"
    "$work/scale-quality" > "$work/scale-quality.log" 2>&1 || { cat "$work/scale-quality.log"; exit 1; }
    cat "$work/scale-quality.log"
    exit 0
fi
mode=atlas
if [ "${VV_TEST_CUDA_KERNEL:-0}" = 1 ]; then
    "$toolkit/bin/nvcc" -arch=sm_75 -cubin tools/rgb-to-nv12-probe.cu -o "$work/rgb-to-nv12.cubin"
    mode=
fi
${CC:-cc} -I"$toolkit/include" -I"$prefix/include" tools/cuda-egl-nvenc-probe.c \
    $(pkg-config --cflags --libs egl gbm libdrm glesv2) -L"$toolkit/lib64/stubs" -lcuda \
    "$prefix/lib/libvesktop_ffmpeg.so" -Wl,-rpath,"$prefix/lib" -o "$work/probe"
cd "$work"
if [ "${1:-}" = --ab ]; then
    if [ "$mode" != atlas ]; then
        echo "The paired benchmark requires the EGL atlas" >&2
        exit 2
    fi
    for codec in h264_nvenc hevc_nvenc; do
        for fps in 30 60; do
            run=0
            for input in cuda hybrid hybrid cuda; do
                run=$((run + 1))
                log="$codec-$fps-$run-$input.log"
                set -- env -u VV_TEST_CUDA_BENCH_HYBRID VV_TEST_CUDA_BENCH=1
                if [ "$input" = hybrid ]; then set -- "$@" VV_TEST_CUDA_BENCH_HYBRID=1; fi
                if [ "${VV_TEST_CUDA_BENCH_SAMPLE:-0}" = 1 ]; then
                    "$@" ./probe gl draw "$codec" "$fps" atlas > "$log" 2>&1 &
                    probe_pid=$!
                    {
                        sleep 1
                        while kill -0 "$probe_pid" 2>/dev/null; do
                            date -Is
                            nvidia-smi --query-gpu=utilization.gpu,utilization.encoder,memory.used --format=csv,noheader,nounits
                            nvidia-smi --query-compute-apps=pid,used_memory --format=csv,noheader,nounits |
                                awk -F, -v pid="$probe_pid" '$1 == pid {print "computeMiB=" $2}'
                            sleep 1
                        done
                    } > "$log.resources"
                    wait "$probe_pid" || { cat "$log"; exit 1; }
                else
                    "$@" ./probe gl draw "$codec" "$fps" atlas > "$log" 2>&1 || { cat "$log"; exit 1; }
                fi
                grep -E '^A/B |^Decoded red frames: [0-9]+$' "$log"
            done
        done
    done
    exit 0
fi
for codec in h264_nvenc hevc_nvenc; do
    for fps in 30 60; do
        log="$codec-$fps.log"
        set -- gl draw "$codec" "$fps"
        if [ -n "$mode" ]; then set -- "$@" "$mode"; fi
        if ! ./probe "$@" > "$log" 2>&1; then
            cat "$log"
            exit 1
        fi
        grep -E 'Decoded red frames: 120|packets,' "$log"
    done
done
