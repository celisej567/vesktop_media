# 9. Diagnostics and tests

## The log

`~/.config/vesktop/logs/vesktop_media.log` (the log directory Vesktop gives `initialize`), rotated to
`vesktop_media.log.1` at `maxLogBytes` (5 MB by default). Each line: time, level (`V` / `I` / `W` / `E`), area, message.
`VESKTOP_MEDIA_LOG_STDERR=1` also prints to stderr; before `initialize` everything goes to stderr. libwebrtc's own
warnings and errors appear under `webrtc`; Vesktop's renderer adds its Go Live trace lines under the area `js`,
prefixed `[Vesktop]` (`consoleLog`).

### Crashes

On Linux the module catches the signals of a crash (`common/crash_handler_linux.cc`: SIGSEGV, SIGBUS, SIGILL,
SIGFPE, SIGABRT, SIGTRAP), in any thread of the process, and writes them to the log with `write(2)` only:

```
[crash] SIGSEGV (code 1) at address 0x0, thread 391905 "Voice", vesktop_media.node build id 14b7277a…
[crash] instruction vesktop_media.node+0xb79e0
[crash]   #0 vesktop_media.node+0x115de9
…
```

then hands the signal to the handler before it (Chromium's crashpad, or the default action: a core dump, which
`coredumpctl` shows on most distributions). The offsets are into the build named by the build id, which the log also
gives at `initialize` (`engine: vesktop_media.node build id …`); `llvm-symbolizer --obj=vesktop_media.node 0x<offset>`
names the functions with that same file (it keeps its symbol table). Vesktop adds the line
`vesktop: window process gone: <reason>, exit code <n>` when the window's process ends (`killed, exit code 9` is a
SIGKILL, which no handler sees: an out-of-memory killer (the kernel's, systemd-oomd, or one like earlyoom / nohang,
which logs only to its own journal unit and picks the process with the highest `oom_score_adj`: Chromium raises it
for page processes, so the window's is the first victim even when something else used the memory; the log gives it
at `initialize`), or Chromium's browser process, which writes why only to its own output. The `process memory` and
`system available` at the end of the `video: send:` lines show how the memory went), and keeps Electron's
minidumps in `~/.config/vesktop/Crashpad` (`crashReporter`, nothing is uploaded). `scripts/test.sh` checks the handler
(`VESKTOP_MEDIA_TEST_CRASH=1` crashes the worker 1 s after `initialize`, `tools/crash.js`).

### Lines worth knowing

| Line | Meaning |
|---|---|
| `engine: initialize: {…}` | the options `index.js` passed |
| `conn: VoiceConnection user … ssrc … context …` | a connection (call `default`, stream `stream`) |
| `conn: IP discovery: <ip>:<port> (<n> ms)` | UDP works; no such line = nothing came back from the SFU |
| `conn: encryption: aead_aes256_gcm_rtpsize` | the key arrived, media can flow |
| `conn: audio packets in the last 10 s (default): sent N, from <user> M; udp in: R rtp, C rtcp, D undecryptable, U unknown ssrc` | every 10 s. A user that cannot be heard: `from <user> 0` with `udp in: 0 rtp` means the SFU sends nothing; packets that are undecryptable or of an unknown ssrc mean we drop them |
| `...; pings: N sent, M echoed, T timed out (rtt R ms), S other short packets` | the end of the same line: the keepalive pings. Discord shows the ping from the server's answers (`13 37 f0 0d` + sequence); every timed out one counts as 4000 ms there (`echoed` is the answers received). The first few packets that are neither discovery, ping answer nor RTP / RTCP are logged as `unexpected packet` with their bytes |
| `engine: capture processing at 48000 Hz, 1 channel(s)` | the rate libwebrtc processes the capture at (16000 outside a call before the engine's own sender is installed, see [03](03-audio.md)) |
| `engine: processing applied: aec=1 ns=0 agc=1 nc=1 (model 1, denoiser RNNoise)` | the processing that really runs: echo cancellation, suppression, gain control, the noise cancellation flag, the selected model and the denoiser behind the flag (`none`, `RNNoise`, `DeepFilterNet`); only when it changes |
| `engine: noise model: N` | `setNoiseModel` (0 standard, 1 RNNoise, 2 DeepFilterNet) |
| `rnnoise: loaded <path>`, `deepfilter: loaded <path>`, `deepfilter: ready in N ms` | the denoiser libraries, from the module's own directory; `ready` is the model being loaded. `cannot create the DeepFilterNet state` means the fallback to the standard suppression |
| `engine: noise canceller: N us per 10 ms frame on average` | every 10 s while RNNoise / DeepFilterNet runs: its cost on the capture thread (the budget is 10000) |
| `engine: mic test: queue A to B samples, U underruns, D dropped in the last 2 s` | every 2 s while the mic test runs: the loopback queue (30 ms = 1440 samples is the normal depth) |
| `conn: SFU REMB (stream): 4200 kbit/s` | the server's limit for what we send, when it changes |
| `video: video send stream: H265 (hevc_nvenc) pt 101 rtx 102, 1 layers, ssrc …, screen (smooth)` | the codec, the encoder in brackets (`libvpx`, `libx264`, `libx265`, `h264_nvenc`, `hevc_nvenc`), what is sent |
| `video: layer: max … kbit/s, encoder active` / `idle until viewers ask for pixels` | the plan of each layer |
| `video: send: N frames encoded, 1920x1080, M kbit/s media (target T), X fps in / Y encoded, source S frames, wants P px, smooth[, SUSPENDED][, bw limited][, cpu limited], process memory R MB` | every 5 s while sending: the actual encoder resolution, bitrate and frame rate, why it is limited, and the process' resident memory |
| `video: encoder h264_nvenc (libvesktop_ffmpeg.so (bundled)): available` / `not available` | the result of probing an encoder |
| `ffmpeg: [h264_vaapi @ 0x…] …` | FFmpeg's own warnings and errors (and libva's, AMF's, x264's, x265's through it): why an encoder does not open or fails. A line repeated right away is counted, at most 500 a process |
| `video: h264_vaapi: VA-API driver on /dev/dri/renderD128: <vendor>` / `does not open at WxH (<error>)` | the VA driver in use (e.g. Mesa's radeonsi), and an encoder that did not open |
| `video: ffmpeg … (avcodec …): h264=1 h265=1` | which FFmpeg decodes what |
| `video: waiting for a frame from <user> ssrc …: packets, pt, frames key / delta, decoded` | a remote video that shows nothing yet (key frame watchdog) |
| `video: receive <user> ssrc …: WxH, pt N (decoder), K kbit/s, F fps decoded / R rendered, QP Q, … dropped, … freezes, … packets lost, … NACK, … PLI` | every 5 s per remote video once it shows: what the sender sends and what was lost on the way. `QP` is the average quantizer of the frames in those 5 s (H.264 / H.265 0–51, VP8 / VP9 0–127; `?` when the decoder does not report it): a high one is detail the sender's encoder left out, which no decoder brings back |
| `portal: Portal picker: node_id=…, source type 2, app <desktop file>` | what the system picker returned |
| `pipewire: format: 2560x1440, video format 8, 60/1 fps` | the negotiated capture format |
| `pipewire: capture ended: source closed` | the window / output went away |
| `soundshare: sink input N: <app> (pid P) on sink S` | an application's audio being captured |
| `camera: camera <guid> started: 1920x1080 @ 30` | a camera mode actually in use |

To see which codec a stream uses:

```bash
grep -a "video send stream" ~/.config/vesktop/logs/vesktop_media.log | tail -3
```

## The fake SFU

`tools/fake-sfu.js` hosts the module under Electron's Node (`ELECTRON_RUN_AS_NODE=1`) against a local fake SFU. It
needs no Discord servers, uses fake capture and sends traffic only to 127.0.0.1. It checks:

* IP discovery and the `onConnect` info, keepalive pings;
* the `aead_aes256_gcm_rtpsize` layout: it decrypts every packet with the known key;
* the receive path: it re-encrypts our own audio as remote user 222 and checks the inbound stats;
* video send: our fake camera (or a PipeWire node) is sent back as user 222's camera and must come out of the
  video sink again;
* video receive: a test clip encoded with the `ffmpeg` CLI (VP8, H.264, H.265) must be decoded into RGBA frames;
* the speaking callback for the remote user (from the reflected audio) and the ping callback (the fake SFU answers
  pings the way Discord's servers do, `13 37 f0 0d`);
* `rankRtcRegions`; it dumps `getFilteredStats` to `fake-sfu-stats.json`.

For an incoming video stream, `vesktopVideoSinkDrops` reports the counters for its
registered JS sink. `backpressure` counts frames skipped while the previous frame
still holds the sink's credit. `preparationFailed` counts frames that could not be
prepared or queued. The counters start at zero on sink registration. The field is
`null` when there is no sink. WebRTC's `framesDropped` continues to report its
own upstream counter.

Start the process with `VESKTOP_MEDIA_SINK_TIMING=1` to populate
`vesktopVideoSinkTiming` with the sample count, total and maximum microseconds
from native credit reservation through construction of the JS frame object.
The interval includes pixel conversion, time in the JS queue, and frame packing.
It ends before the JS callback runs. Chromium presentation latency is outside
this interval. Run `scripts/benchmark-decode.py` with this environment variable
to collect the same counters alongside CPU time and RSS.

Set `VESKTOP_MEDIA_ENCODER_TIMING=1` to log cumulative microseconds for
`ToI420`, frame submission and packet retrieval when each FFmpeg encoder
session closes. NVENC submission and retrieval measure time inside the
FFmpeg calls. VA-API submission also includes its upload. The logs include
submission attempts, receive calls and emitted packets so sessions that
closed during fallback can be compared.

Options: `--seconds`, `--vad <dB>`, `--video VP8|H264|H265`, `--recv-video`, `--late-join`, `--layers 2`,
`--wants-late`, `--js-inactive`, `--switch-camera`, `--golive-camera`, `--screen <node>`, `--expect-source-end`, `--soundshare <pid>`,
`--video-bitrate <bps>`, `--tuning <preset>,<aq>,<bufferMs>`, `--dave-reset`, `--real-audio`, `--trace`, `--clip-dir <dir>`. Environment of the module for tests:
`VESKTOP_MEDIA_PIPEWIRE_NODE`, `VESKTOP_MEDIA_ENCODER`, `VESKTOP_MEDIA_LOG_STDERR`, and for the fake microphone
`VESKTOP_MEDIA_FAKE_MIC=speech` (noise floor and voiced bursts) or `file:<mono 16-bit WAV>` (looped, at the capture
rate), and `VESKTOP_MEDIA_FAKE_MIC_RATE` (its capture rate, 48000 by default).

`tools/noise-models.js` checks the noise models (below).

## scripts/test.sh

Runs against `build/out/vesktop_media.node`:

| Case | Guards against |
|---|---|
| undefined symbols | a dependency that would only fail when its code path runs ([02](02-build.md)) |
| noise models (`tools/noise-models.js`) | the extension: RNNoise by default and it processes frames, DeepFilterNet runs and its state is created, Standard is libwebrtc's suppression, nothing runs with the flag off |
| noise models at 44.1 kHz (`VESKTOP_MEDIA_FAKE_MIC_RATE=44100`) | a microphone at another rate than 48 kHz, as Windows records: the model still processes it (resampled) |
| two environments (`tools/two-environments.js`: a worker next to the main thread) | the callbacks of one environment go on working after the other one was torn down (the page loaded again in the same renderer process) |
| exit with a connection (`tools/exit-with-connection.js`) | Node's environment teardown finalizing a connection that was not destroyed (as when Vesktop restarts) must not abort the renderer ([01](01-architecture.md)) |
| speaking / silent | the send gate: every packet decrypts; silence = 10 Opus silence frames, then nothing; the remote user is reported as speaking; the ping callback gets the server's answer |
| `--tuning quality,on,1500` (x264) | the encoder tuning: H.264 opens with it, reopens without it mid-stream and goes on sending |
| `--dave-reset` | a transition that turns DAVE off without an MLS group: the JS thread stays responsive |
| receive VP8 / H.264 / H.265, H.264 joined mid-stream | decoders; the key frame watchdog |
| send camera, `--wants-late`, `--js-inactive`, two layers | the encoder idles until viewers ask; layers forced active; simulcast |
| `--switch-camera` (the fake source has a second camera, "Strobe Video Source 2") | the selected camera changed in a call: the call's own video report names the new camera within 1.5 s |
| `--golive-camera` | Go Live with a device |
| Go Live from a PipeWire node (GStreamer test pattern, "Source" size) | screen capture; sink wants 0 must not idle a stream |
| source closed mid-stream | `global_remove` ends the stream instead of freezing it |
| stream audio (`VV_TEST_AUDIO=1` only) | soundshare of one process |

Not covered by `test.sh` (they need a real microphone, a compositor or a call): which microphone source the module
records from, the mic test's sound (levels, pulsing), the portal picker, real calls. Those were checked by hand.

The stream audio test plays a tone into a temporary PulseAudio null sink. That changes the machine's audio graph
(the default output, or Easy Effects, can follow the new sink and lose the real device), so it runs only on
request. No other test touches the audio setup.

The PipeWire cases need `gst-launch-1.0` with `pipewiresink` and `pw-dump`; the video receive cases need the `ffmpeg`
CLI. Missing tools skip their cases.

### Observed hardware decode modes

`getVideoPipelineCapabilities().decoderBackends` includes `observedModes`.
Each entry records the decoder-reported FFmpeg `profileId`, frame `width` and
`height`, and the CPU readback `pixelFormat` and `bitDepth`. A missing or
unknown profile is returned as `null`. Observations are limited to 32 entries
per codec and backend across all devices used in the process. They show modes
that produced usable frames. Hardware limits and stability require separate
verification.

On Linux, each `drmDevices` entry reports whether its render node opened in
`drmCapabilities.renderNodeOpened`. The same object holds the kernel's
declared PRIME import/export and sync object/timeline flags. A `null` flag
means the query could not be made. PRIME and sync object flags describe the
render node's kernel interface. Importing a concrete format and modifier and
exchanging a frame between devices require their own verification.

`eglCaptureModes` lists up to 256 recent records from the running process's
PipeWire capture path. A record includes the EGL render node when identified,
the DRM fourcc, and the modifier as a fixed-width hexadecimal string to
preserve all 64 bits in JavaScript. Records with `frameRead: false` describe
EGL declarations and include the `externalOnly` flag. A separate record with
`frameRead: true` means that the native capture path imported and read a
frame with those attributes. EGL declarations do not verify Chromium import.

`observedEncoderModes` records the backend, input format, dimensions and
configured frame rate of each recent FFmpeg encoder mode that produced a
nonempty packet. The configured rate is the encoder time base at opening.
Measure output cadence independently. `encoderProbes` still reports the
short initialization probes that run without an active send stream.

With `VESKTOP_MEDIA_SINK_TIMING=1`, inbound `vesktopVideoSinkTiming` also
reports `jsPayloadBytes` written to JS frame payloads and
`intermediateRgbaBytes` written by the RGBA path before that copy. The
counters refer to successfully prepared frames for the current sink.
FFmpeg readback, intermediate planar conversions, and Chromium transfers
are outside these counters.

Use `VV_TEST_PIPEWIRE_FALLBACK=1 bash scripts/test.sh` on x86-64 glibc with
PipeWire and GStreamer to inject one invalid DMA-BUF descriptor and check
that the stream renegotiates shared memory and continues delivering frames.

On Windows, `dxgiAdapters` records the adapter index and LUID. For each
non-software adapter it also reports the result of D3D11 video device
initialization and of querying the video interface. Each advertised decoder
profile GUID includes the driver's NV12/P010 format responses. A successful
declaration does not imply that a decoder session opened or returned a frame.
Those outcomes are reported separately in `decoderBackends`.

On Linux, set `VESKTOP_MEDIA_PIPEWIRE_TIMING=1` for a capture summary at
teardown. The summary separates acquire and release fence calls (including
failures), elapsed CPU-side time preparing and submitting EGL/GL commands, wall
time inside synchronous readback, and bytes read into the padded I420
planes. It also reports shared-memory conversion and delivery to the
WebRTC source. Submission time includes context binding, import and I420
allocation. Readback may wait for GPU execution. Frame repeats and encoder
completion are outside the delivery measurement.

For repeated Linux hardware-decoder teardown checks, run
`tools/repeated-receive.js <absolute-addon-path> <cuda|vaapi> [cycles]` with
Electron and `ELECTRON_RUN_AS_NODE=1` from a scratch directory. Each cycle
receives two H.264/NV12 streams and exits its Node Worker. The runner checks
descriptor counts after warmup and reports RSS and GPU descriptors.

A capture that falls back from DMA-BUF gives the shared-memory path three
seconds to deliver its first usable frame. If no frame arrives, Vesktop
reports the desktop source ended. This timeout applies only to fallback,
so a healthy source can remain unchanged and use normal frame repeats.

`VESKTOP_MEDIA_SCALE_TIMING=1` reports the number of source frames cropped
and scaled, the number of scaled buffers reused for repeated desktop frames,
and the logical I420 output bytes generated by scaling. The encoder timing
summary's `acceptedI420Bytes` counts the logical I420 bytes accepted by
FFmpeg. It excludes stride padding and rejected sends. Because hardware
backends can perform internal copies and alignment, this is an input size
measurement and does not report actual GPU bus traffic.

The encoder timing summary includes `sendAgain`, pending frame metadata
counts, and the number and latency of packets matched to submissions by PTS.
The pending counts measure Vesktop's metadata queue. The driver may hold
additional buffers. Matched latency runs from the start of the FFmpeg send
call through receipt of the packet, excluding WebRTC transport.


## Linux screen share capture modes

Compare the capture and encoder lines in `vesktop_media.log`. `CUDA NV12 capture active` confirms that EGL/CUDA interop opened. `CUDA NV12 pipeline` confirms that NVENC opened with GPU input. `hybrid pipeline` indicates hardware encoding from CPU-backed input.

With `VESKTOP_MEDIA_ENCODER_TIMING=1`, the `NVENC input` summary reports accepted CUDA frames and I420 bytes when an encoder context closes. `CUDA capture totals` separates readbacks by consumer, including the local sink. A sink readback can occur while NVENC continues to accept CUDA frames. The [video send guide](05-video-send.md#switching-capture-input-during-a-stream) describes fallback and retry.
