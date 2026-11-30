#!/usr/bin/env python3
"""Compare two addon builds with the same Go Live source and bitrate target."""

import argparse
import json
import os
from pathlib import Path
import re
import resource
import statistics
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def report(output, prefix):
    for line in output.splitlines():
        if prefix in line:
            return json.loads(line.split(prefix, 1)[1])
    raise ValueError(f"Missing {prefix!r} in fake SFU output")


def gpu_peaks(output, pid):
    columns = []
    devices = {}
    fields = {"sm": "smPercent", "enc": "encoderPercent", "dec": "decoderPercent", "fb": "framebufferMiB"}
    for line in output.splitlines():
        cells = line.split()
        if cells[:3] == ["#", "gpu", "pid"]:
            columns = cells[1:]
            continue
        if not columns or len(cells) < len(columns) or cells[1] != str(pid):
            continue
        device = devices.setdefault(cells[0], {"samples": 0, **dict.fromkeys(fields.values())})
        device["samples"] += 1
        for column, key in fields.items():
            if column in columns:
                value = cells[columns.index(column)]
                if value.isdigit():
                    device[key] = max(device[key] or 0, int(value))
    if not columns:
        raise SystemExit(f"nvidia-smi pmon did not return a statistics table:\n{output}")
    return devices


def run(args, module, backend, directory):
    env = dict(os.environ, ELECTRON_RUN_AS_NODE="1", TMPDIR=directory,
               VESKTOP_MEDIA_ENCODER=backend, VESKTOP_MEDIA_DECODER="software",
               VESKTOP_MEDIA_TEST_I420="0")
    for key in ("VESKTOP_MEDIA_TEST_PACKED_FORMAT", "VESKTOP_MEDIA_ENCODER_TIMING",
                "VESKTOP_MEDIA_DECODER_TIMING", "VESKTOP_MEDIA_SINK_TIMING"):
        env.pop(key, None)
    source = ["--screen", args.screen_node] if args.screen_node else ["--golive-camera"]
    command = [args.electron.resolve(), ROOT / "tools/fake-sfu.js", module.resolve(),
               "--seconds", str(args.seconds), "--video", args.codec, *source,
               "--video-bitrate", str(args.bitrate)]
    if args.layers == 2:
        command += ["--layers", "2", "--require-live-layers"]
    with tempfile.TemporaryFile(mode="w+t") as samples:
        monitor = subprocess.Popen(["nvidia-smi", "pmon", "-s", "um"], stdout=samples,
                                   stderr=subprocess.STDOUT) if args.sample_nvidia else None
        try:
            before = resource.getrusage(resource.RUSAGE_CHILDREN)
            with subprocess.Popen(command, env=env, cwd=directory, text=True, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE) as child:
                try:
                    output, errors = child.communicate(timeout=args.seconds + 30)
                except subprocess.TimeoutExpired:
                    child.kill()
                    child.communicate()
                    raise
            after = resource.getrusage(resource.RUSAGE_CHILDREN)
        finally:
            if monitor:
                monitor.terminate()
                monitor.wait()
        samples.seek(0)
        gpu = gpu_peaks(samples.read(), child.pid) if monitor and child.returncode == 0 else None
    if child.returncode:
        raise SystemExit(output + errors)
    video = report(output, " outbound video: ")
    sink = report(output, " video sink: ")
    counts = report(output, " summary ")
    software, hardware = ("libx264", "h264_nvenc") if args.codec == "H264" else ("libx265", "hevc_nvenc")
    expected = software if backend == "software" else hardware
    implementation = f"FFmpeg {expected}"
    sink_size = "1280x720"
    layers = None
    if args.layers == 2:
        implementation = f"SimulcastEncoderAdapter ({implementation}, {implementation})"
        sink_size = "640x360"
        layers = report(output, " outbound layers: ")
    if video["encoder"] != implementation or video["codec"] != args.codec or sink["size"] != sink_size:
        raise SystemExit(f"Expected {implementation} and {sink_size} loopback; got {video}, {sink}")
    log_dir = next(line.split(" native logs in ", 1)[1] for line in output.splitlines()
                   if " native logs in " in line)
    native_log = (Path(log_dir) / "vesktop_media.log").read_text()
    if f"video bitrate override: {args.bitrate}\n" not in native_log:
        raise SystemExit(f"Bitrate override not observed in {log_dir}")
    if not re.search(rf"{expected}: (?:\w+ pipeline, )?1280x720 @ 30, {args.bitrate // 1000} kbit/s,", native_log):
        raise SystemExit(f"Encoder session at requested size, rate and bitrate not observed in {log_dir}")
    if layers and not re.search(rf"{expected}: (?:\w+ pipeline, )?640x360 @ 30, {args.bitrate // 4000} kbit/s,", native_log):
        raise SystemExit(f"Lower simulcast session at the requested bitrate not observed in {log_dir}")
    cpu_ms = round(1000 * (after.ru_utime + after.ru_stime - before.ru_utime - before.ru_stime))
    return {"cpuMs": cpu_ms, "codec": args.codec, "encoder": video["encoder"], "encoded": video["framesEncoded"],
            "received": sink["frames"], "videoPackets": counts["rtp"]["101"],
            "mediaBitrate": video["mediaBitrate"], "bitrateTarget": args.bitrate, "nvidiaPeaks": gpu, "layers": layers}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("--current", type=Path, default=ROOT / "build/out/vesktop_media.node")
    parser.add_argument("--electron", type=Path, default=ROOT.parents[1] / "node_modules/electron/dist/electron")
    parser.add_argument("--bitrate", type=int, default=1_000_000)
    parser.add_argument("--codec", choices=("H264", "H265"), default="H264")
    parser.add_argument("--screen-node", help="Use a 1920×1080 @ 30 FPS PipeWire node instead of the fake camera")
    parser.add_argument("--layers", type=int, choices=(1, 2), default=1, help="Require media on both simulcast SSRCs")
    parser.add_argument("--seconds", type=int, default=5)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--nvenc", action="store_true", help="Also require real NVENC on both builds")
    parser.add_argument("--sample-nvidia", action="store_true", help="Collect NVIDIA pmon samples for the benchmark PID")
    args = parser.parse_args()
    if args.bitrate < 1 or args.seconds < 3 or args.repeats < 1:
        parser.error("Use a positive bitrate, at least three seconds and at least one repetition")
    if args.layers == 2 and args.screen_node:
        parser.error("The two-layer test uses the Go Live camera")

    cases = [(f"{name}-{backend}", module, backend)
             for backend in (("software", "nvenc") if args.nvenc else ("software",))
             for name, module in (("baseline", args.baseline), ("current", args.current))]
    results = {name: [] for name, _, _ in cases}
    with tempfile.TemporaryDirectory(prefix="vesktop-encode-bench-") as directory:
        for repeat in range(args.repeats):
            start = repeat % len(cases)
            for name, module, backend in cases[start:] + cases[:start]:
                sample = run(args, module, backend, directory)
                results[name].append(sample)
                print(json.dumps({"case": name, "repeat": repeat + 1, **sample}), flush=True)
    fields = ("cpuMs", "encoded", "received", "videoPackets", "mediaBitrate")
    print(json.dumps({"medians": {name: {key: statistics.median(row[key] for row in rows) for key in fields}
                                   for name, rows in results.items()}}))


if __name__ == "__main__":
    main()
