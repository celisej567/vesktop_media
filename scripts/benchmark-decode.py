#!/usr/bin/env python3
"""Compare two simultaneous receive streams against a software RGBA baseline."""

import argparse
import json
import os
from pathlib import Path
import resource
import statistics
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]


def run(electron, module, codec, seconds, work, clips, second_size, fps, decoder, sink):
    env = dict(os.environ, TMPDIR=work, ELECTRON_RUN_AS_NODE="1", VESKTOP_MEDIA_DECODER=decoder,
               VESKTOP_MEDIA_ENCODER="software", VESKTOP_MEDIA_TEST_I420=str(int(sink == "i420")))
    env.pop("VESKTOP_MEDIA_TEST_PACKED_FORMAT", None)
    env.pop("VESKTOP_MEDIA_TEST_PACKED_FORMAT_SECOND", None)
    if sink == "planar":
        env["VESKTOP_MEDIA_TEST_PACKED_FORMAT"] = "NV12" if decoder in {"cuda", "vaapi"} else "I420"
        if decoder == "auto":
            env["VESKTOP_MEDIA_TEST_PACKED_FORMAT_SECOND"] = "I420,NV12"
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    result = subprocess.run(
        [electron, ROOT / "tools/fake-sfu.js", module, "--seconds", str(seconds),
         "--recv-video", codec, "--multi-receive", "--watch-resources", "--clip-dir", clips,
         "--second-size", second_size, "--receive-fps", str(fps)],
        cwd=work, env=env, capture_output=True, text=True, timeout=seconds + 30,
    )
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    if result.returncode:
        raise SystemExit(result.stdout + result.stderr)
    streams = {}
    backends = {}
    sink_drops = {}
    sink_timing = [None, None]
    samples = []
    layouts = {}
    for line in result.stdout.splitlines():
        if " inbound video from 222: " in line:
            backends["first"] = json.loads(line.split(" inbound video from 222: ", 1)[1])["decoder"]
        if " packed layouts: " in line:
            layouts["first"] = json.loads(line.split(" packed layouts: ", 1)[1])
        if " resource samples: " in line:
            samples = json.loads(line.split(" resource samples: ", 1)[1])
        if " sink drops: " in line:
            sink_drops = json.loads(line.split(" sink drops: ", 1)[1])
        if " sink timing: " in line:
            sink_timing = json.loads(line.split(" sink timing: ", 1)[1])
        for name, marker in (("first", " video sink: "), ("second", " second video sink: ")):
            if marker in line:
                stats = json.loads(line.split(marker, 1)[1])
                streams[name] = stats["frames"]
                if name == "second":
                    backends[name] = stats["decoder"]
                    if stats.get("layouts"):
                        layouts[name] = stats["layouts"]
    if streams.keys() != {"first", "second"} or backends.keys() != streams.keys():
        raise SystemExit(result.stdout + result.stderr)
    if decoder in {"cuda", "vaapi"} and set(backends.values()) != {f"FFmpeg {decoder}"}:
        raise SystemExit(f"{decoder} was requested, but streams used {backends}\n" + result.stdout + result.stderr)
    if sink == "planar":
        required = "NV12" if decoder in {"cuda", "vaapi"} else "I420"
        for name, backend in backends.items():
            expected = "NV12" if decoder == "auto" and backend != "FFmpeg" else required
            if not any(layout.endswith("/" + expected) for layout in layouts.get(name, {})):
                raise SystemExit(f"Missing {expected} for {name}: {layouts}")
    cpu_ms = round(1000 * ((after.ru_utime - before.ru_utime) + (after.ru_stime - before.ru_stime)))
    activity = None
    if len(samples) >= 2:
        window_ms = samples[-1]["atMs"] - samples[0]["atMs"]
        if window_ms > 0:
            cpu_window_ms = (samples[-1]["cpuUs"] - samples[0]["cpuUs"]) / 1000
            activity = {"windowMs": round(window_ms), "cpuMs": round(cpu_window_ms),
                        "cpuPercentOfOneCore": round(100 * cpu_window_ms / window_ms, 1)}
    return {"cpuMs": cpu_ms, "steadyState": activity, "frames": streams, "decoders": backends, "layouts": layouts,
            "sinkDrops": {name: sink_drops.get(name) for name in streams},
            "sinkTiming": dict(zip(("first", "second"), sink_timing)),
            "sampledPeakRssBytes": max((sample["rss"] for sample in samples), default=None)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("--current", type=Path, default=ROOT / "build/out/vesktop_media.node")
    parser.add_argument("--electron", type=Path, default=ROOT.parents[1] / "node_modules/electron/dist/electron")
    parser.add_argument("--clips", type=Path, required=True, help="Directory of pre-encoded clips")
    parser.add_argument("--codec", choices=("H264", "H265"), default="H264")
    parser.add_argument("--second-size", default="640x480", help="Resolution of the second pre-encoded stream")
    parser.add_argument("--receive-fps", type=int, choices=(15, 30, 60), default=15)
    parser.add_argument("--seconds", type=int, default=6)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--hardware", action="append", choices=("cuda", "vaapi"), default=[],
                        help="Compare a forced hardware decoder on the selected sink")
    parser.add_argument("--skip-rgba", action="store_true", help="Skip the two RGBA reference cases")
    parser.add_argument("--planar-sink", action="store_true",
                        help="Negotiate I420 or NV12 as the Chromium sink does")
    parser.add_argument("--auto", action="store_true", help="Include the current automatic decoder policy")
    args = parser.parse_args()
    if args.seconds < 2 or args.repeats < 1:
        parser.error("expected at least two seconds and one repetition")
    suffix = args.codec.lower()
    stem = f"clip-g{args.receive_fps}"
    if args.receive_fps != 15:
        stem += f"-{args.receive_fps}fps"
    for clip in (f"{stem}.{suffix}", f"{stem}-{args.second_size}.{suffix}"):
        if not (args.clips / clip).is_file():
            parser.error(f"missing pre-encoded clip: {args.clips / clip}")
    sink = "planar" if args.planar_sink else "i420"
    cases = [] if args.skip_rgba else [
        ("baseline-rgba", args.baseline.resolve(), "software", "rgba"),
        ("current-rgba", args.current.resolve(), "software", "rgba"),
    ]
    cases.append((f"current-{sink}", args.current.resolve(), "software", sink))
    if args.auto:
        cases.append((f"current-auto-{sink}", args.current.resolve(), "auto", sink))
    for backend in dict.fromkeys(args.hardware):
        cases.append((f"current-{backend}-{sink}", args.current.resolve(), backend, sink))
    results = {case[0]: [] for case in cases}
    with tempfile.TemporaryDirectory(prefix="vesktop-decode-bench-") as directory:
        for repeat in range(args.repeats):
            order = repeat % len(cases)
            for name, module, decoder, case_sink in cases[order:] + cases[:order]:
                sample = run(args.electron.resolve(), module, args.codec, args.seconds,
                             directory, args.clips.resolve(), args.second_size, args.receive_fps, decoder, case_sink)
                results[name].append(sample["cpuMs"])
                print(json.dumps({"case": name, "repeat": repeat + 1, **sample}), flush=True)
    print(json.dumps({"medianCpuMs": {name: statistics.median(values) for name, values in results.items()}}))


if __name__ == "__main__":
    main()
