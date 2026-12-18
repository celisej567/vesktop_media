// Fake Discord SFU for testing the media module without Discord's servers.
//
//   ELECTRON_RUN_AS_NODE=1 electron tools/fake-sfu.js <path to .node> [--video VP8|H264] [--recv-video VP8|H264]
//                                                   [--seconds 5] [--vad <dB>]
//
// --vad sets a manual VAD threshold (default -100 = always speaking); 0 means never speaking
// --recv-video (VP8, H264 or H265) streams a test clip (encoded with the ffmpeg CLI) as user "222"'s camera and checks that
//   frames come out of the module's video sink. --clip-dir <dir> keeps the encoded clips there and reuses them
//   (lets a test hide the system FFmpeg from the module)
//
// Must run under Electron (ELECTRON_RUN_AS_NODE=1): the module then runs as in Vesktop, with Electron's allocator
// and its libffmpeg (an H.264 decoding fallback). Uses fake audio/video capture, nothing real is recorded or sent anywhere,
// all traffic goes to 127.0.0.1.
//
// What it checks:
//   * IP discovery request/response, onConnect transport info
//   * keepalive pings (0x1337cafe + u32 LE sequence, answered with 0x1337f00d), ping callback
//   * aead_aes256_gcm_rtpsize RTP/RTCP layout: decrypts every packet with a known key
//   * receive path: re-encrypts our own audio as remote user "222" (ssrc 9999) and checks inbound stats
//   * video send path (--video VP8): our camera (fake capture) is sent back as user "222"'s camera, so it
//     must come out of the video sink again
//   * video receive path (--recv-video): video callback, first frame callback, decoded RGBA frames, stats
//   * rankRtcRegions latency pings
//   * dumps getFilteredStats(ALL) to fake-sfu-stats.json

"use strict";
const dgram = require("dgram");
const crypto = require("crypto");
const fs = require("fs");
const os = require("os");
const path = require("path");

const args = process.argv.slice(2);
const modulePath = args.find(a => !a.startsWith("--"));
if (!modulePath) {
    console.error("usage: fake-sfu.js <module.node> [--video VP8|H264] [--seconds N]");
    process.exit(2);
}
const opt = name => {
    const i = args.indexOf(name);
    return i >= 0 ? args[i + 1] : undefined;
};
const VIDEO = opt("--video");
const SECONDS = Number(opt("--seconds") ?? 5);
const VAD_THRESHOLD = Number(opt("--vad") ?? -100);
const RECV_VIDEO = opt("--recv-video");
const LOOP_VIDEO = VIDEO && !RECV_VIDEO; // our own video reflected as the remote camera
const LAYERS = Number(opt("--layers") ?? 1); // simulcast layers of our video
const REQUIRE_LIVE_LAYERS = args.includes("--require-live-layers");
if (REQUIRE_LIVE_LAYERS && (!LOOP_VIDEO || LAYERS !== 2))
    throw new Error("--require-live-layers requires --video and --layers 2 without --recv-video");
const REQUIRE_CONTINUOUS_VIDEO = args.includes("--require-continuous-video");
if (REQUIRE_CONTINUOUS_VIDEO && (!LOOP_VIDEO || LAYERS !== 1))
    throw new Error("--require-continuous-video requires one outgoing video layer");
const outgoingLayers = new Map();
// --wants-late: like a real call. No alwaysSendVideo; viewers ask for pixels only 1.5 s after the camera started.
// The module must report the layer as active meanwhile (the gateway forwards only active streams), but send nothing
const WANTS_LATE = args.includes("--wants-late");
// --js-inactive: the layers arrive with `active: false`, as Discord's JS creates them (it takes the flag back
// from our setOnVideoCallback report). The module must start them anyway
const JS_INACTIVE = args.includes("--js-inactive");
// --screen <node>: Go Live (stream connection) from that PipeWire node instead of the portal pick
const SCREEN_NODE = opt("--screen");
const fullscreenMarker = args.includes("--fullscreen-marker") ? require("./fullscreen-marker.js") : null;
const SCREEN_1080P = SCREEN_NODE && process.env.VESKTOP_MEDIA_TEST_SCREEN_1080P === "1";
const RESIZE_SCREEN = process.env.VESKTOP_MEDIA_TEST_RESIZE_SCREEN === "1";
if (RESIZE_SCREEN && !SCREEN_1080P) throw new Error("Screen resize test requires the 1080p screen mode");
const screenSizes = [];
const screenWidth = SCREEN_1080P ? 1920 : 1280;
const screenHeight = SCREEN_1080P ? 1080 : 720;
// --expect-source-end: the screen source goes away during the test; setOnDesktopSourceEnded must fire
const EXPECT_SOURCE_END = args.includes("--expect-source-end");
// --kill <pid>: that process (the captured window's) is killed 1.5 s after the desktop source was set
const KILL_PID = Number(opt("--kill") ?? 0);
let sourceEnded = false;
// --switch-camera: the selected camera is changed during the call (voice.setVideoInputDevice); the call must send
// the new one at once (its own video report names the new camera), not when something else changes its video
const SWITCH_CAMERA = args.includes("--switch-camera");
// --switch-codec: Discord's JS changes the video codec during the call (another payload type, the layers come back with
// `active: false`, see --js-inactive); the recreated stream must send again
const SWITCH_CODEC = args.includes("--switch-codec");
const EXPECT_ENCODER_EXHAUSTION = args.includes("--expect-encoder-exhaustion");
const encoderFallbacks = [];
let framesAtCodecSwitch = null;
let cameraSwitchedAt = 0, cameraSwitchedMs = null;
// --no-destroy: the connection is not destroyed before exiting, so Node's environment teardown (as when the window is
// reloaded or Vesktop restarts) finalizes it: that once aborted the renderer (exit code 134)
const NO_DESTROY = args.includes("--no-destroy");
// --golive-camera: Go Live with a device (setGoLiveDevices) from the fake camera
const GOLIVE_CAMERA = args.includes("--golive-camera");
const SWITCH_CAPTURE_PIPELINE = args.includes("--switch-capture-pipeline");
const RESIZE_CUDA_CAMERA = args.includes("--resize-cuda-camera");
if (RESIZE_CUDA_CAMERA && (!GOLIVE_CAMERA || !REQUIRE_CONTINUOUS_VIDEO))
    throw new Error("--resize-cuda-camera requires --golive-camera and --require-continuous-video");
const CHECK_PREVIEW_VISIBILITY = args.includes("--check-preview-visibility");
// --video-bitrate <bps>: Vesktop's override (transport option vesktopVideoBitrate) on Go Live
const VIDEO_BITRATE = opt("--video-bitrate");
// --tuning <preset>,<aq>,<bufferMs> (quality,on,1500): setVideoEncoderTuning before the call, and the plain tuning again 1.5 s into the video (a running
// encoder must reopen with it and go on sending)
const TUNING = opt("--tuning");
let framesAtTuning = null;
// --soundshare <pid>: with --golive-camera, share that process's audio (setTransportOptions soundsharePid); the
// reflected audio must come back with sound in it
const SOUNDSHARE_PID = opt("--soundshare");
let soundshareAttached = false;
let soundshareOk = true;
// Linux: a PipeWire node taken as the portal's pick. Windows: "screen:<id>" or "window:<HWND>", as the Go Live picker
// passes them (--screen screen:0 captures the first screen)
if (SCREEN_NODE && process.platform !== "win32") process.env.VESKTOP_MEDIA_PIPEWIRE_NODE = SCREEN_NODE;
const CLIP_DIR = opt("--clip-dir");
const RECEIVE_FPS = Number(opt("--receive-fps") ?? 15);
if (![15, 30, 60].includes(RECEIVE_FPS)) throw new Error("Invalid --receive-fps: expected 15, 30 or 60");
const SECOND_SIZE = opt("--second-size") ?? "640x480";
if (!/^[1-9]\d{1,3}x[1-9]\d{1,3}$/.test(SECOND_SIZE) || SECOND_SIZE.split("x").some(size => Number(size) % 2)) {
    throw new Error("Invalid --second-size: expected even width and height");
}
// --dump-frame <file>: the last frame out of the video sink as a binary PPM (to look at, e.g. the cursor in a screen)
const DUMP_FRAME = opt("--dump-frame");
const PACKED_FORMAT = process.env.VESKTOP_MEDIA_TEST_PACKED_FORMAT;
const SECOND_PACKED_FORMAT = process.env.VESKTOP_MEDIA_TEST_PACKED_FORMAT_SECOND ?? PACKED_FORMAT;
const EMIT_PACKED_FRAMES = args.includes("--emit-packed-frames");
if (EMIT_PACKED_FRAMES && (!process.send || !PACKED_FORMAT || process.env.VESKTOP_MEDIA_SINK_TIMING !== "1"))
    throw new Error("--emit-packed-frames requires Node IPC, an expected packed format and sink timing");
const sampleClock = () => performance.timeOrigin + performance.now();
const videoSentAt = new Map();
const RESIZE_RECEIVE = args.includes("--resize-receive");
const WATCH_RESOURCES = args.includes("--watch-resources");
const HOLD_SINK_CREDIT = args.includes("--hold-sink-credit");
const VERIFY_RED = args.includes("--verify-red");
const DECODER_PREFERENCES = process.env.VESKTOP_MEDIA_TEST_DECODER_PREFERENCES;
const SWITCH_DECODER_PREFERENCES = process.env.VESKTOP_MEDIA_TEST_SWITCH_DECODER_PREFERENCES;
let secondFramesAtDecoderSwitch = null;

const receiveResources = [];
function sampleResources() {
    const cpu = process.cpuUsage();
    return {
        atMs: performance.now(),
        cpuUs: cpu.user + cpu.system,
        rss: process.memoryUsage.rss(),
        descriptors: fs.readdirSync("/proc/self/fd").length
    };
}
// DAVE epoch 1 + transition 0 without an MLS group: DAVE turns off, which once deadlocked the JS thread
const DAVE_RESET = args.includes("--dave-reset");
// --late-join: the clip has a single key frame and streaming starts after it, as if we joined mid-stream;
// the key frame is only sent again when the module asks for it with an RTCP PLI
const LATE_JOIN = args.includes("--late-join");
const TRACE = args.includes("--trace"); // log every audio packet

const MODE = "aead_aes256_gcm_rtpsize";
const KEY = Buffer.alloc(32, 7);
const SELF_SSRC = 4321;
const REMOTE_SSRC = 9999;
const REMOTE_VIDEO_SSRC = 7000;
const SECOND_VIDEO_SSRC = 7100;
const MULTI_RECEIVE = RECV_VIDEO && args.includes("--multi-receive");
const VIDEO_PT = 101;

const t0 = Date.now();
const log = (...a) => console.log(String(Date.now() - t0).padStart(6), ...a);

const workDir = fs.mkdtempSync(path.join(os.tmpdir(), "fake-sfu-"));
const voice = require(path.resolve(modulePath));

const counts = { discovery: 0, ping: 0, rtp: {}, rtcp: 0, pli: 0, decryptOk: 0, decryptFail: 0 };
let keyFrameRequested = false;
let reflectCounter = 0;
let videoStarted = false;
let wantsAt = null;
let selfVideoActive = null; // `active` of the first self video report

function rtpAadLength(p) {
    const cc = p[0] & 0x0f;
    const x = (p[0] >> 4) & 1;
    return 12 + 4 * cc + (x ? 4 : 0);
}

// rtpsize AEAD: [unencrypted AAD][ciphertext][16 byte tag][4 byte nonce counter]
function decrypt(p, aadLen) {
    const nonce = p.subarray(p.length - 4);
    const body = p.subarray(aadLen, p.length - 4);
    const iv = Buffer.alloc(12);
    nonce.copy(iv, 0);
    const d = crypto.createDecipheriv("aes-256-gcm", KEY, iv);
    d.setAAD(p.subarray(0, aadLen));
    d.setAuthTag(body.subarray(body.length - 16));
    return { nonce, plain: Buffer.concat([d.update(body.subarray(0, body.length - 16)), d.final()]) };
}

function encrypt(header, plain) {
    const nonce = Buffer.alloc(4);
    nonce.writeUInt32LE(reflectCounter++, 0);
    const iv = Buffer.alloc(12);
    nonce.copy(iv, 0);
    const c = crypto.createCipheriv("aes-256-gcm", KEY, iv);
    c.setAAD(header);
    return Buffer.concat([header, c.update(plain), c.final(), c.getAuthTag(), nonce]);
}

// ------------------------------------------------------------------ test clip for --recv-video

const { execFileSync } = require("child_process");

// Encoded frames of a 2 s test pattern.
function encodeClip(codec, large = false) {
    const gop = LATE_JOIN ? "1000" : String(RECEIVE_FPS);
    const rateSuffix = RECEIVE_FPS === 15 ? "" : `-${RECEIVE_FPS}fps`;
    const high10 = process.env.VESKTOP_MEDIA_TEST_HIGH10 === "1";
    const out = path.join(CLIP_DIR ?? workDir, `clip-g${gop}${rateSuffix}${high10 ? "-10bit" : ""}${large ? "-" + SECOND_SIZE : ""}${VERIFY_RED ? "-red" : ""}.` + codec.toLowerCase());
    const enc = {
        VP8: ["-c:v", "libvpx", "-deadline", "realtime", "-g", gop, "-b:v", "300k", "-f", "ivf"],
        H264: ["-c:v", "libx264", "-profile:v", high10 ? "high10" : "baseline", "-tune", "zerolatency", "-g", gop, "-x264-params", "aud=1", "-f", "h264"],
        H265: ["-c:v", "libx265", "-tune", "zerolatency", "-g", gop, "-x265-params", "aud=1:repeat-headers=1:log-level=error", "-f", "hevc"]
    }[codec];
    const dimensions = large ? SECOND_SIZE : "320x240";
    const source = VERIFY_RED ? `color=c=red:size=${dimensions}:rate=${RECEIVE_FPS}` : `testsrc=size=${dimensions}:rate=${RECEIVE_FPS}`;
    if (!fs.existsSync(out)) execFileSync("ffmpeg", ["-loglevel", "error", "-f", "lavfi", "-i", source, "-t", "2", "-pix_fmt", high10 ? "yuv420p10le" : "yuv420p", ...enc, "-y", out]);
    const data = fs.readFileSync(out);
    const frames = [];
    if (codec === "VP8") {
        for (let o = data.readUInt16LE(6); o + 12 <= data.length; ) {
            const size = data.readUInt32LE(o);
            frames.push(data.subarray(o + 12, o + 12 + size));
            o += 12 + size;
        }
        return frames;
    }
    // Annex B NAL units grouped into access units at each access unit delimiter
    const nals = [];
    let start = -1;
    for (let i = 0; i + 3 <= data.length; i++) {
        if (data[i] === 0 && data[i + 1] === 0 && data[i + 2] === 1) {
            if (start >= 0) nals.push(data.subarray(start, data[i - 1] === 0 ? i - 1 : i));
            start = i + 3;
            i += 2;
        }
    }
    if (start >= 0) nals.push(data.subarray(start));
    let au = null;
    for (const n of nals) {
        if (codec === "H264" ? (n[0] & 0x1f) === 9 : ((n[0] >> 1) & 0x3f) === 35) {
            if (au?.length) frames.push(au);
            au = [];
        } else au?.push(n);
    }
    if (au?.length) frames.push(au);
    return frames;
}

// RTP payloads of one frame (RFC 7741 VP8, RFC 6184 H.264 / RFC 7798 H.265 single NAL or fragmentation
// units), at most 1100 bytes each
function packetize(codec, frame) {
    const MAX = 1100;
    const out = [];
    if (codec === "VP8") {
        for (let o = 0; o < frame.length; o += MAX)
            out.push(Buffer.concat([Buffer.from([o === 0 ? 0x10 : 0x00]), frame.subarray(o, o + MAX)]));
        return out;
    }
    for (const nal of frame) {
        if (nal.length <= MAX) {
            out.push(nal);
            continue;
        }
        const h265 = codec === "H265";
        const headerSize = h265 ? 2 : 1;
        const type = h265 ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f;
        const indicator = h265 ? [(nal[0] & 0x81) | (49 << 1), nal[1]] : [(nal[0] & 0xe0) | 28];
        for (let o = headerSize; o < nal.length; o += MAX) {
            const first = o === headerSize, last = o + MAX >= nal.length;
            const fu = (first ? 0x80 : 0) | (last ? 0x40 : 0) | type;
            out.push(Buffer.concat([Buffer.from([...indicator, fu]), nal.subarray(o, o + MAX)]));
        }
    }
    return out;
}

function startRemoteVideo(port, address, ssrc, large = false) {
    const frames = encodeClip(RECV_VIDEO, large);
    const larger = RESIZE_RECEIVE && !large ? encodeClip(RECV_VIDEO, true) : null;
    log(`streaming ${frames.length} ${RECV_VIDEO} frames (ssrc ${ssrc})`);
    const jitterKeyframe = large && process.env.VESKTOP_MEDIA_TEST_JITTER_KEYFRAME === "1";
    let videoSeq = 0;
    let i = 0;
    const timer = setInterval(() => {
        if (LATE_JOIN) {
            // skip the key frame (index 0) unless it was asked for
            if (i % frames.length === 0 && !keyFrameRequested) i++;
            if (keyFrameRequested) {
                keyFrameRequested = false;
                i = Math.ceil(i / frames.length) * frames.length;
            }
        }
        // New SPS/PPS/VPS arrive on an IDR, with the same RTP clock and SSRC.
        const clip = larger && Math.floor(i / frames.length) % 2 === 1 ? larger : frames;
        const frame = clip[i++ % frames.length];
        const interval = 90000 / RECEIVE_FPS;
        // Shorten one timestamp interval at a keyframe without changing the send cadence.
        const jitter = jitterKeyframe && i === frames.length + 1 ? interval / 2 : 0;
        const ts = (i * interval - jitter) >>> 0;
        if (jitter) log("shortened keyframe RTP interval:", interval - jitter);
        const payloads = packetize(RECV_VIDEO, frame);
        if (EMIT_PACKED_FRAMES && !large) videoSentAt.set(ts, sampleClock());
        payloads.forEach((payload, n) => {
            const header = Buffer.alloc(12);
            header[0] = 0x80;
            header[1] = VIDEO_PT | (n === payloads.length - 1 ? 0x80 : 0);
            header.writeUInt16BE(videoSeq++ & 0xffff, 2);
            header.writeUInt32BE(ts, 4);
            header.writeUInt32BE(ssrc, 8);
            sock.send(encrypt(header, payload), port, address);
        });
    }, 1000 / RECEIVE_FPS);
    timer.unref();
    if (WATCH_RESOURCES && ssrc === REMOTE_VIDEO_SSRC) {
        const watch = setInterval(() => receiveResources.push(sampleResources()), 2000);
        watch.unref();
    }
}

const video = { callbacks: [], firstFrame: null, frames: 0, size: null, nonBlack: false };
const secondVideo = { firstFrame: null, frames: 0, size: null, nonBlack: false };

const sock = dgram.createSocket("udp4");
sock.on("message", (msg, from) => {
    // IP discovery: u16 type=1, u16 len=70, u32 ssrc, char[64] address, u16 port
    if (msg.length === 74 && msg.readUInt16BE(0) === 1) {
        counts.discovery++;
        log("discovery request, ssrc", msg.readUInt32BE(4));
        const r = Buffer.alloc(74);
        r.writeUInt16BE(2, 0);
        r.writeUInt16BE(70, 2);
        msg.copy(r, 4, 4, 8);
        r.write("10.20.30.40", 8);
        r.writeUInt16BE(4242, 72);
        sock.send(r, from.port, from.address);
        return;
    }

    // keepalive / latency ping: 0x1337cafe + u32 LE sequence. Discord's voice servers answer 0x1337f00d + the same
    // sequence (seen in a real call), so does this one
    if (msg.length === 8 && msg.readUInt32BE(0) === 0x1337cafe) {
        counts.ping++;
        log("ping seq", msg.readUInt32LE(4));
        const answer = Buffer.from(msg);
        answer.writeUInt32BE(0x1337f00d, 0);
        sock.send(answer, from.port, from.address);
        return;
    }

    if (msg[0] >> 6 !== 2) {
        log("unknown packet", msg.length, msg.toString("hex"));
        return;
    }

    const pt = msg[1];
    if (pt >= 200 && pt <= 206) {
        counts.rtcp++;
        try {
            const { plain } = decrypt(msg, 8);
            counts.decryptOk++;
            // compound packet: the first 8 bytes are clear, the rest is the decrypted plaintext
            const rtcp = Buffer.concat([msg.subarray(0, 8), plain]);
            for (let o = 0; o + 4 <= rtcp.length; ) {
                const fmt = rtcp[o] & 0x1f, type = rtcp[o + 1], len = (rtcp.readUInt16BE(o + 2) + 1) * 4;
                if (type === 206 && fmt === 1 && o + 12 <= rtcp.length && rtcp.readUInt32BE(o + 8) === REMOTE_VIDEO_SSRC) {
                    counts.pli++;
                    keyFrameRequested = true;
                }
                o += len;
            }
        } catch {
            counts.decryptFail++;
        }
        return;
    }

    const payloadType = pt & 0x7f;
    counts.rtp[payloadType] = (counts.rtp[payloadType] ?? 0) + 1;
    const ssrcKey = "ssrc" + msg.readUInt32BE(8);
    counts[ssrcKey] = (counts[ssrcKey] ?? 0) + 1;
    const aadLen = rtpAadLength(msg);
    let plain;
    try {
        plain = decrypt(msg, aadLen).plain;
        counts.decryptOk++;
    } catch {
        counts.decryptFail++;
        return;
    }

    if (TRACE && payloadType === 120) {
        const extLen = (msg[0] & 0x10) ? msg.readUInt16BE(14) * 4 : 0;
        const payload = plain.subarray(extLen);
        log("rtp", "seq", msg.readUInt16BE(2), "ts", msg.readUInt32BE(4), "m", msg[1] >> 7, "ext", plain.subarray(0, extLen).toString("hex"), "payload", payload.length, payload.subarray(0, 4).toString("hex"));
    }

    if (RECV_VIDEO && !videoStarted && payloadType === 120) {
        videoStarted = true;
        startRemoteVideo(from.port, from.address, REMOTE_VIDEO_SSRC);
        if (MULTI_RECEIVE) startRemoteVideo(from.port, from.address, SECOND_VIDEO_SSRC, true);
    }

    if ((REQUIRE_LIVE_LAYERS || REQUIRE_CONTINUOUS_VIDEO) && payloadType === VIDEO_PT) {
        const ssrc = msg.readUInt32BE(8);
        if (ssrc === SELF_SSRC + 1 || ssrc === SELF_SSRC + 3) {
            const now = performance.now();
            const layer = outgoingLayers.get(ssrc) ?? { packets: 0, wireBytes: 0, markers: 0, firstMs: now };
            layer.lastMs = now;
            layer.packets++;
            layer.wireBytes += msg.length;
            if (pt & 0x80) {
                if (REQUIRE_CONTINUOUS_VIDEO || SWITCH_CAPTURE_PIPELINE) {
                    layer.maxMarkerGapMs = layer.lastMarkerMs
                        ? Math.max(layer.maxMarkerGapMs, now - layer.lastMarkerMs) : 0;
                    layer.lastMarkerMs = now;
                }
                if (SWITCH_CAPTURE_PIPELINE) {
                    const timestamp = msg.readUInt32BE(4);
                    if (layer.lastTimestamp !== undefined && ((timestamp - layer.lastTimestamp) | 0) <= 0)
                        layer.backwardsTimestamps = (layer.backwardsTimestamps ?? 0) + 1;
                    layer.lastTimestamp = timestamp;
                }
                layer.markers++;
            }
            outgoingLayers.set(ssrc, layer);
        }
    }

    // our own video (media, not RTX) back as 222's camera
    // with --layers 2 the lower layer: nothing here gives bandwidth feedback, so the upper one gets no bitrate
    const loopSsrc = LAYERS > 1 ? SELF_SSRC + 3 : SELF_SSRC + 1;
    if (LOOP_VIDEO && payloadType === VIDEO_PT && msg.readUInt32BE(8) === loopSsrc) {
        const header = Buffer.from(msg.subarray(0, aadLen));
        header.writeUInt32BE(REMOTE_VIDEO_SSRC, 8);
        sock.send(encrypt(header, plain), from.port, from.address);
    }

    // send our own audio back as if it came from another user
    if (payloadType === 120) {
        const header = Buffer.from(msg.subarray(0, aadLen));
        header.writeUInt32BE(REMOTE_SSRC, 8);
        sock.send(encrypt(header, plain), from.port, from.address);
    }
});

sock.bind(0, "127.0.0.1", () => {
    const port = sock.address().port;
    log("fake SFU on 127.0.0.1:" + port);

    voice.initialize({
        audioSubsystem: "standard",
        logLevel: 2,
        dataDirectory: workDir,
        logDirectory: workDir,
        maxLogBytes: 5000000,
        offloadAdmControls: true,
        asyncVideoInputDeviceInit: false,
        useFakeAudioCapture: !args.includes("--real-audio"), // --real-audio: the real microphone
        useFakeVideoCapture: true
    });
    let allocations = 0;
    const verifyAllocator = VERIFY_RED && !PACKED_FORMAT && process.env.VESKTOP_MEDIA_TEST_I420 !== "1";
    if (verifyAllocator) {
        voice.setImageDataAllocator((width, height) => {
            allocations++;
            return { width, height, data: new Uint8ClampedArray(4 * width * height) };
        });
    }
    if (TUNING) {
        const [preset, aq, bufferMs] = TUNING.split(",");
        voice.setVideoEncoderTuning({ preset, aq, bufferMs: Number(bufferMs) });
    }

    voice.rankRtcRegions([{ region: "local", ips: [`127.0.0.1:${port}`] }], ranked =>
        log("rankRtcRegions ->", JSON.stringify(ranked))
    );

    const streamParameters = [{ type: "audio", ssrc: SELF_SSRC, rid: "", maxBitrate: 64000, soundshare: false }];
    if (VIDEO)
        streamParameters.push({
            type: "video", rid: "100", ssrc: SELF_SSRC + 1, rtxSsrc: SELF_SSRC + 2, quality: 100, active: !JS_INACTIVE,
            maxBitrate: 2500000, maxFrameRate: 30, maxResolution: { type: "fixed", width: screenWidth, height: screenHeight }
        });
    if (VIDEO && LAYERS > 1)
        streamParameters.push({
            type: "video", rid: "50", ssrc: SELF_SSRC + 3, rtxSsrc: SELF_SSRC + 4, quality: 50, active: true,
            maxBitrate: 600000, maxFrameRate: 30, maxResolution: { type: "fixed", width: 640, height: 360 }
        });

    const conn = new voice.VoiceConnection(
        "111",
        {
            ssrc: SELF_SSRC, address: "127.0.0.1", port, modes: [MODE], experiments: [], streamParameters,
            context: SCREEN_NODE || GOLIVE_CAMERA ? "stream" : "default", videoSupported: !!VIDEO, qosEnabled: false
        },
        (err, info) => {
            log("onConnect", JSON.stringify(err), JSON.stringify(info));
            if (err) process.exit(1);

            conn.getEncryptionModes(modes => {
                log("encryption modes", JSON.stringify(modes));
                conn.setOnSpeakingCallback((...a) => log("speaking", JSON.stringify(a)));
                conn.setPingCallback((...a) => log("ping callback", JSON.stringify(a)));
                conn.setOnVideoCallback((...a) => {
                    log("video callback", JSON.stringify(a));
                    const [userId, ssrc, streamId] = a;
                    video.callbacks.push(a);
                    if (SWITCH_CAMERA && cameraSwitchedAt && userId === "111" && streamId === "Strobe Video Source 2" && cameraSwitchedMs === null) {
                        cameraSwitchedMs = Date.now() - cameraSwitchedAt;
                        log("camera switched: own video is now", streamId, "after", cameraSwitchedMs, "ms");
                    }
                    if (userId === "111" && ssrc && selfVideoActive === null) selfVideoActive = a[3]?.every(l => l.active);
                    const output = userId === "222" ? video : MULTI_RECEIVE && userId === "333" ? secondVideo : null;
                    if (!output || !ssrc || !streamId || !(RECV_VIDEO || LOOP_VIDEO)) return;
                    const packedFormat = output === video ? PACKED_FORMAT : SECOND_PACKED_FORMAT;
                    const planar = packedFormat || process.env.VESKTOP_MEDIA_TEST_I420 === "1";
                    const setSink = packedFormat ? voice.setPlanarVideoOutputSink :
                        planar ? voice.setI420VideoOutputSink : voice.setVideoOutputSink;
                    const releaseCredit = () => {
                        if (HOLD_SINK_CREDIT && output === video && output.frames === 1)
                            setTimeout(() => voice.signalVideoOutputSinkReady(streamId), 700);
                        else voice.signalVideoOutputSinkReady(streamId);
                    };
                    setSink(streamId, image => {
                        const receivedAt = EMIT_PACKED_FRAMES ? sampleClock() : 0;
                        output.frames++;
                        if (output === video) fullscreenMarker?.observe(image);
                        if (DUMP_FRAME && output === video) video.last = { width: image.width, height: image.height, data: Buffer.from(image.data) };
                        output.size = `${image.width}x${image.height}`;
                        if (RESIZE_SCREEN && output === video) {
                            if (screenSizes.at(-1)?.size !== output.size) screenSizes.push({ size: output.size, frames: 0 });
                            screenSizes.at(-1).frames++;
                        }
                        if (planar) {
                            const ySize = image.width * image.height;
                            const chromaSize = Math.ceil(image.width / 2) * Math.ceil(image.height / 2);
                            if (image.data.length !== ySize + 2 * chromaSize || !Number.isSafeInteger(image.timestamp))
                                throw new Error("Invalid packed YUV frame");
                            if (packedFormat) {
                                if (!packedFormat.split(",").includes(image.format))
                                    throw new Error(`Expected ${packedFormat}, got ${image.format}`);
                                output.formats ??= {};
                                output.formats[image.format] = (output.formats[image.format] ?? 0) + 1;
                                output.layouts ??= {};
                                const layout = `${output.size}/${image.format}`;
                                output.layouts[layout] = (output.layouts[layout] ?? 0) + 1;
                                output.packedFrames = (output.packedFrames ?? 0) + 1;
                            }
                            if (VERIFY_RED) {
                                const uv = image.format === "NV12";
                                const y = image.data[Math.floor(image.height / 2) * image.width + Math.floor(image.width / 2)];
                                const u = image.data[ySize], v = image.data[ySize + (uv ? 1 : chromaSize)];
                                if (Math.abs(y - 81) > 5 || Math.abs(u - 90) > 5 || Math.abs(v - 240) > 5)
                                    throw new Error(`Unexpected red YUV sample: ${y},${u},${v}`);
                                output.redFrames = (output.redFrames ?? 0) + 1;
                                output.nonBlack = true;
                            } else output.nonBlack ||= image.data.subarray(0, ySize).some(y => y > 100);
                            if (EMIT_PACKED_FRAMES && output === video) {
                                const sentAt = videoSentAt.get(image.rtpTimestamp);
                                videoSentAt.delete(image.rtpTimestamp);
                                const data = Buffer.from(image.data).toString("base64");
                                process.send({ ...image, data, sentAt, receivedAt, ipcSentAt: sampleClock() });
                            }
                            releaseCredit();
                            return;
                        }
                        if (VERIFY_RED) {
                            const center = 4 * (Math.floor(image.height / 2) * image.width + Math.floor(image.width / 2));
                            if (image.data[center] < 225 || image.data[center + 1] > 20 || image.data[center + 2] > 20 ||
                                image.data[center + 3] !== 255)
                                throw new Error("Unexpected red RGBA sample");
                            output.redFrames = (output.redFrames ?? 0) + 1;
                        }
                        // the test pattern is colourful: some pixel must be far from black
                        for (let p = 0; p < image.data.length && !output.nonBlack; p += 4 * 97)
                            if (image.data[p] + image.data[p + 1] + image.data[p + 2] > 200) output.nonBlack = true;
                        releaseCredit();
                    }, true);
                });
                if (EXPECT_ENCODER_EXHAUSTION)
                    conn.setOnVideoEncoderFallbackCallback(codec => encoderFallbacks.push(codec));
                conn.setOnFirstFrameCallback?.((...a) => {
                    log("first frame callback", JSON.stringify(a));
                    if (a[0] === "333") secondVideo.firstFrame = a;
                    else video.firstFrame = a;
                });
                conn.setTransportOptions({
                    selfMute: false,
                    inputMode: 1,
                    inputModeOptions: { vadThreshold: VAD_THRESHOLD, vadAutoThreshold: -1, vadUseKrisp: false, vadLeading: 5, vadTrailing: 25 },
                    fec: true,
                    packetLossRate: 0.3,
                    encodingVoiceBitRate: 64000
                });
                conn.setSelfMute(false);
                const remoteVideo = RECV_VIDEO || LOOP_VIDEO ? [REMOTE_VIDEO_SSRC] : [];
                const users = [{
                    id: "222", ssrc: REMOTE_SSRC, videoSsrc: remoteVideo[0] ?? 0, videoSsrcs: remoteVideo,
                    rtxSsrc: remoteVideo.length ? REMOTE_VIDEO_SSRC + 1 : 0, mute: false, volume: 1
                }];
                if (MULTI_RECEIVE) users.push({
                    id: "333", ssrc: REMOTE_SSRC + 1, videoSsrc: SECOND_VIDEO_SSRC, videoSsrcs: [SECOND_VIDEO_SSRC],
                    rtxSsrc: SECOND_VIDEO_SSRC + 1, mute: false, volume: 1
                });
                if (args.includes("--stream-sync")) {
                    conn.setAvSyncEnabled("222", false);
                    conn.setTransportOptions({ dtx: true });
                }
                conn.mergeUsers(users);
                if (args.includes("--stream-sync")) {
                    conn.setAvSyncEnabled("222", true);
                    conn.setAvSyncEnabled("222", false);
                    conn.setTransportOptions({ dtx: false });
                }
                conn.setTransportOptions({
                    audioEncoder: { type: 120, name: "opus", freq: 48000, pacsize: 960, channels: 1, rate: 64000 },
                    audioDecoders: [{ type: 120, name: "opus", freq: 48000, channels: 2, params: { stereo: "1" } }],
                    videoEncoder: VIDEO
                        ? { name: VIDEO, type: 101, rtxType: 102, params: VIDEO === "H264" ? { "level-asymmetry-allowed": "1", "packetization-mode": "1", "profile-level-id": "4d0033" } : {} }
                        : { name: "", type: 0, rtxType: 0, params: {} },
                    ...(DECODER_PREFERENCES && { vesktopVideoDecoderPreferences: JSON.parse(DECODER_PREFERENCES) }),
                    videoDecoders: VIDEO || RECV_VIDEO ? [{ name: VIDEO || RECV_VIDEO, type: VIDEO_PT, rtxType: VIDEO_PT + 1, params: {} }] : []
                });
                conn.setTransportOptions({ encryptionSettings: { mode: MODE, secretKey: [...KEY] } });
                if (SWITCH_DECODER_PREFERENCES) {
                    setTimeout(() => {
                        secondFramesAtDecoderSwitch = secondVideo.frames;
                        conn.setTransportOptions({ vesktopVideoDecoderPreferences: JSON.parse(SWITCH_DECODER_PREFERENCES) });
                    }, 2000);
                }

                if (DAVE_RESET) {
                    conn.setSecureFramesStateUpdateCallback?.(state => log("secure frames state", JSON.stringify(state)));
                    conn.prepareSecureFramesEpoch("1", 1, "123456789");
                    conn.prepareSecureFramesTransition(0, 1, () => log("dave transition 0 prepared"));
                    log("dave reset done, JS thread alive");
                }

                const previewCounts = { before: 0, hidden: 0, snapshot: 0, restored: 0 };
                if (CHECK_PREVIEW_VISIBILITY) {
                    const streamId = String(SELF_SSRC + 1);
                    let phase = "before";
                    function registerPreview() {
                        voice.setI420VideoOutputSink(streamId, () => {
                            if (phase) ++previewCounts[phase];
                            voice.signalVideoOutputSinkReady(streamId);
                        }, false);
                    }
                    registerPreview();
                    setTimeout(() => {
                        phase = null; // allow a frame queued just before hiding to finish
                        voice.setLocalPreviewVisible(false);
                    }, 1500);
                    setTimeout(() => { phase = "hidden"; }, 1750);
                    setTimeout(() => {
                        voice.setI420VideoOutputSink(streamId, () => {
                            ++previewCounts.snapshot;
                            registerPreview();
                        }, true);
                    }, 2800);
                    setTimeout(() => {
                        phase = "restored";
                        voice.setLocalPreviewVisible(true);
                    }, 3400);
                }
                if (VIDEO && GOLIVE_CAMERA) {
                    conn.setGoLiveDevices({ videoInputDeviceId: "Strobe Video Source", audioInputDeviceId: SOUNDSHARE_PID ? "" : "default" });
                    if (SOUNDSHARE_PID) {
                        conn.setOnSoundshare?.(attached => { soundshareAttached = attached; log("soundshare attached", attached); });
                        conn.setOnSoundshareFailed?.((...a) => log("soundshare failed", JSON.stringify(a)));
                        conn.setTransportOptions({ soundsharePid: Number(SOUNDSHARE_PID), soundshareEventDriven: true, soundshareLoopback: false });
                    }
                    conn.setTransportOptions({
                        encodingVideoWidth: 1280, encodingVideoHeight: 720, encodingVideoFrameRate: 30,
                        encodingVideoBitRate: 2500000, encodingVideoMinBitRate: 500000, encodingVideoMaxBitRate: 3500000,
                        encodingVideoDegradationPreference: 1, remoteSinkWantsPixelCount: 921600, remoteSinkWantsMaxFramerate: 30
                    });
                    if (VIDEO_BITRATE) conn.setTransportOptions({ vesktopVideoBitrate: Number(VIDEO_BITRATE) });
                    if (SWITCH_CAPTURE_PIPELINE) voice.setCapturePipelineMode("gpu-resident");
                    conn.setVideoBroadcast(true);
                    if (SWITCH_CAPTURE_PIPELINE) {
                        setTimeout(() => voice.setCapturePipelineMode("hybrid"), 1600);
                        setTimeout(() => voice.setCapturePipelineMode("auto"), 3200);
                    }
                    if (RESIZE_CUDA_CAMERA) {
                        const resize = (width, height) => conn.setTransportOptions({
                            encodingVideoWidth: width, encodingVideoHeight: height, remoteSinkWantsPixelCount: width * height
                        });
                        setTimeout(() => resize(640, 360), 1600);
                        setTimeout(() => resize(1280, 720), 3200);
                    }
                } else if (VIDEO && SCREEN_NODE) {
                    if (KILL_PID) setTimeout(() => process.kill(KILL_PID), 1500);
                    if (process.platform === "win32") {
                        const [type, sourceId] = SCREEN_NODE.split(":");
                        conn.setDesktopSourceWithOptions({ type, sourceId });
                    } else {
                        conn.setDesktopSourceWithOptions({ type: "prepicked", sourceId: "prepicked:0" });
                    }
                    conn.setOnDesktopSourceEnded?.((...a) => { sourceEnded = true; log("desktop source ended", JSON.stringify(a)); });
                    // what Discord sends for the "Source" resolution: no size, remoteSinkWantsPixelCount 0, no
                    // alwaysSendVideo. The encoder must still run
                    const capped = process.env.VESKTOP_MEDIA_TEST_SCREEN_720P === "1";
                    conn.setTransportOptions({
                        encodingVideoWidth: capped || SCREEN_1080P ? screenWidth : 0,
                        encodingVideoHeight: capped || SCREEN_1080P ? screenHeight : 0, encodingVideoFrameRate: 30,
                        encodingVideoBitRate: 2500000, encodingVideoMinBitRate: 500000, encodingVideoMaxBitRate: 3500000,
                        encodingVideoDegradationPreference: 1, remoteSinkWantsPixelCount: 0, remoteSinkWantsMaxFramerate: 30
                    });
                    if (VIDEO_BITRATE) conn.setTransportOptions({ vesktopVideoBitrate: Number(VIDEO_BITRATE) });
                    conn.setVideoBroadcast(true);
                    if (RESIZE_SCREEN) {
                        setTimeout(() => conn.setTransportOptions({ encodingVideoWidth: 1280, encodingVideoHeight: 720 }), 3000);
                        setTimeout(() => conn.setTransportOptions({ encodingVideoWidth: 1920, encodingVideoHeight: 1080 }), 6000);
                    }
                } else if (VIDEO)
                    voice.getVideoInputDevices(devices => {
                        log("video devices", JSON.stringify(devices));
                        if (devices[0]) voice.setVideoInputDevice(devices[0].guid || devices[0].name);
                        conn.setTransportOptions({
                            encodingVideoWidth: 1280, encodingVideoHeight: 720, encodingVideoFrameRate: 30,
                            encodingVideoBitRate: 2500000, encodingVideoMinBitRate: 150000, encodingVideoMaxBitRate: 2500000,
                            encodingVideoDegradationPreference: 2,
                            remoteSinkWantsPixelCount: 921600, remoteSinkWantsMaxFramerate: 30,
                            // nothing gives bandwidth feedback here, so force the encoder on
                            ...(WANTS_LATE ? { remoteSinkWantsPixelCount: 0 } : { keyframeInterval: 2000, alwaysSendVideo: true })
                        });
                        if (WANTS_LATE)
                            setTimeout(() => {
                                log("viewers want pixels now; video packets so far:", counts.rtp[VIDEO_PT] ?? 0);
                                wantsAt = counts.rtp[VIDEO_PT] ?? 0;
                                conn.setTransportOptions({ remoteSinkWantsPixelCount: 921600, remoteSinkWantsMaxFramerate: 30 });
                            }, 1500);
                        conn.setVideoBroadcast(true);
                        if (TUNING)
                            setTimeout(() => {
                                framesAtTuning = video.frames;
                                log("tuning back to auto: frames so far", video.frames);
                                voice.setVideoEncoderTuning({ preset: "auto", aq: "auto", bufferMs: 0 });
                            }, 1500);
                        if (SWITCH_CAMERA)
                            setTimeout(() => {
                                cameraSwitchedAt = Date.now();
                                voice.setVideoInputDevice("Strobe Video Source 2");
                            }, 1500);
                        if (SWITCH_CODEC)
                            setTimeout(() => {
                                framesAtCodecSwitch = video.frames;
                                log("codec switch: frames so far", video.frames);
                                conn.setTransportOptions({
                                    streamParameters: streamParameters.map(p => (p.type === "video" ? { ...p, active: false } : p)),
                                    videoEncoder: { name: VIDEO, type: VIDEO_PT, rtxType: VIDEO_PT + 7, params: {} }
                                });
                            }, 1500);
                    });

                setTimeout(() => {
                    conn.getFilteredStats(7, stats => {
                        const s = typeof stats === "string" ? JSON.parse(stats) : stats;
                        fs.writeFileSync("fake-sfu-stats.json", JSON.stringify(s, null, 1));
                        const inbound = s.inbound?.find(u => u.id === "222")?.audio;
                        log("inbound from 222:", inbound ? `${inbound.packetsReceived} packets, ssrc ${inbound.ssrc}, level ${inbound.audioLevel}` : "none");
                        if (SOUNDSHARE_PID) {
                            const heard = soundshareAttached && inbound?.packetsReceived > 0 && inbound?.audioLevel > 0;
                            log("soundshare:", JSON.stringify({ attached: soundshareAttached, packets: inbound?.packetsReceived ?? 0, level: inbound?.audioLevel ?? 0 }));
                            soundshareOk = heard;
                        }
                        log("summary", JSON.stringify(counts));
                        let videoOk = soundshareOk && (!EXPECT_SOURCE_END || sourceEnded);
                        if (RECV_VIDEO || LOOP_VIDEO) {
                            const v = s.inbound?.find(u => u.id === "222")?.videos?.[0];
                            log("inbound video from 222:", v ? JSON.stringify({ ssrc: v.ssrc, codec: v.codecName, decoder: v.decoderImplementationName, framesDecoded: v.framesDecoded, width: v.width, height: v.height, packets: v.rtpStats?.packets }) : "none");
                            log("video sink:", JSON.stringify({ frames: video.frames, size: video.size, nonBlack: video.nonBlack, firstFrame: video.firstFrame }));
                            if (DUMP_FRAME && video.last) {
                                const { width, height, data } = video.last;
                                const rgb = Buffer.alloc(width * height * 3);
                                for (let i = 0, o = 0; i < width * height * 4; i += 4, o += 3) data.copy(rgb, o, i, i + 3);
                                fs.writeFileSync(DUMP_FRAME, Buffer.concat([Buffer.from(`P6 ${width} ${height} 255\n`), rgb]));
                            }
                            const size = LOOP_VIDEO ? (LAYERS > 1 ? "640x360" : "1280x720") : "320x240";
                            // a screen or window keeps its size and aspect ratio, scaled down into 1280x720 when larger
                            const fitted = sz => {
                                const [w, h] = (sz ?? "0x0").split("x").map(Number);
                                return w > 0 && h > 0 && w <= screenWidth && h <= screenHeight;
                            };
                            if (PACKED_FORMAT) {
                                log("packed video:", PACKED_FORMAT, video.packedFrames ?? 0);
                                videoOk = videoOk && video.packedFrames >= 10 &&
                                    PACKED_FORMAT.split(",").every(format => video.formats?.[format] >= 5);
                                log("packed layouts:", JSON.stringify(video.layouts));
                            }
                            if (VERIFY_RED) {
                                log("verified red frames:", video.redFrames ?? 0);
                                videoOk = videoOk && video.redFrames === video.frames && video.redFrames >= 10;
                                if (verifyAllocator) videoOk = videoOk && allocations >= video.redFrames;
                            }
                            const sizeOk = RESIZE_RECEIVE ?
                                Object.entries(video.layouts ?? {}).some(([layout, count]) => layout.startsWith("320x240/") && count >= 10) &&
                                Object.entries(video.layouts ?? {}).some(([layout, count]) => layout.startsWith(SECOND_SIZE + "/") && count >= 10) :
                                SCREEN_NODE ? fitted(video.size) : video.size === size;
                            videoOk = videoOk && video.frames >= 10 && sizeOk && video.nonBlack && video.firstFrame != null && v?.framesDecoded > 0;
                            const byteCountFormat = process.env.VESKTOP_MEDIA_TEST_SINK_BYTE_COUNTS;
                            if (byteCountFormat) {
                                const timing = v?.vesktopVideoSinkTiming;
                                const rgba = byteCountFormat === "RGBA";
                                const bytesPerFrame = 320 * 240 * (rgba ? 4 : 1.5);
                                log("sink byte counts:", JSON.stringify(timing));
                                videoOk = videoOk && timing?.samples >= 10 &&
                                    timing.jsPayloadBytes === timing.samples * bytesPerFrame &&
                                    timing.intermediateRgbaBytes === (rgba ? timing.jsPayloadBytes : 0);
                            }
                            if (RESIZE_SCREEN) {
                                log("screen size sequence:", JSON.stringify(screenSizes));
                                const expected = ["1920x1080", "1280x720", "1920x1080"];
                                videoOk = videoOk && screenSizes.length === expected.length &&
                                    screenSizes.every((stage, index) => stage.size === expected[index] && stage.frames >= 10);
                            }
                            if (MULTI_RECEIVE) {
                                if (SWITCH_DECODER_PREFERENCES) {
                                    const after = secondVideo.frames - secondFramesAtDecoderSwitch;
                                    log("decoder preference switch:", JSON.stringify({ before: secondFramesAtDecoderSwitch, after }));
                                    videoOk = videoOk && secondFramesAtDecoderSwitch >= 10 && after >= 10;
                                }
                                const second = s.inbound?.find(u => u.id === "333")?.videos?.[0];
                                log("second video sink:", JSON.stringify({ ...secondVideo, decoder: second?.decoderImplementationName }));
                                videoOk = videoOk && secondVideo.frames >= 10 && secondVideo.size === SECOND_SIZE &&
                                    secondVideo.nonBlack && secondVideo.firstFrame != null && second?.framesDecoded > 0;
                                const firstDrops = v?.vesktopVideoSinkDrops;
                                const secondDrops = second?.vesktopVideoSinkDrops;
                                if (HOLD_SINK_CREDIT || WATCH_RESOURCES)
                                    log("sink drops:", JSON.stringify({ first: firstDrops, second: secondDrops }));
                                if (process.env.VESKTOP_MEDIA_SINK_TIMING === "1") {
                                    const timings = [v?.vesktopVideoSinkTiming, second?.vesktopVideoSinkTiming];
                                    log("sink timing:", JSON.stringify(timings));
                                    if (HOLD_SINK_CREDIT)
                                        videoOk = videoOk && timings.every(t => t?.samples >= 10 &&
                                            t.totalMicroseconds >= t.maxMicroseconds && t.maxMicroseconds > 0);
                                }
                                if (HOLD_SINK_CREDIT) {
                                    videoOk = videoOk && firstDrops?.backpressure >= 5 &&
                                        firstDrops.backpressure > secondDrops?.backpressure &&
                                        firstDrops.preparationFailed === 0 && secondDrops.preparationFailed === 0;
                                }
                            }
                            if (WANTS_LATE) {
                                log("late wants:", JSON.stringify({ selfVideoActive, videoPacketsBeforeWants: wantsAt, total: counts.rtp[VIDEO_PT] }));
                                videoOk = videoOk && selfVideoActive === true && wantsAt === 0;
                            }
                            if (LOOP_VIDEO) {
                                const out = s.outbound?.videos?.[0];
                                log("outbound video:", out ? JSON.stringify({ ssrc: out.ssrc, codec: out.codecName, encoder: out.encoderImplementationName, framesEncoded: out.framesEncoded, mediaBitrate: out.mediaBitrate, substreams: out.substreams?.length }) : "none");
                                videoOk = videoOk && out?.framesEncoded > 0;
                                if (REQUIRE_CONTINUOUS_VIDEO) {
                                    const layer = outgoingLayers.get(SELF_SSRC + 1);
                                    log("outbound continuity:", JSON.stringify(layer ?? null));
                                    videoOk = videoOk && layer?.markers >= 20 &&
                                        layer.maxMarkerGapMs < 1000 && performance.now() - layer.lastMarkerMs < 1000;
                                }
                                if (REQUIRE_LIVE_LAYERS) {
                                    const layers = [SELF_SSRC + 1, SELF_SSRC + 3].map(ssrc => {
                                        const stat = out?.substreams?.find(sub => sub.ssrc === ssrc && !sub.isRTX);
                                        return {
                                            ssrc, ...outgoingLayers.get(ssrc), width: stat?.width, height: stat?.height,
                                            ...(SWITCH_CAPTURE_PIPELINE ? { keyFrames: stat?.frameCounts?.keyFrames } : {})
                                        };
                                    });
                                    log("outbound layers:", JSON.stringify(layers));
                                    videoOk = videoOk && layers.every((layer, index) =>
                                        layer.markers >= 10 && layer.packets >= layer.markers &&
                                        layer.width === (index ? 640 : 1280) && layer.height === (index ? 360 : 720) &&
                                        (!SWITCH_CAPTURE_PIPELINE ||
                                            (layer.maxMarkerGapMs < 1000 && !layer.backwardsTimestamps && layer.keyFrames >= 3)));
                                    videoOk = videoOk && Math.min(...layers.map(layer => layer.lastMs)) -
                                        Math.max(...layers.map(layer => layer.firstMs)) >= 100;
                                }
                            }
                        }
                        if (CHECK_PREVIEW_VISIBILITY) {
                            log("preview visibility:", JSON.stringify(previewCounts));
                            videoOk = videoOk && previewCounts.before > 0 && previewCounts.hidden === 0 &&
                                previewCounts.snapshot === 1 && previewCounts.restored > 0;
                        }
                        if (EXPECT_ENCODER_EXHAUSTION) {
                            log("encoder fallback callbacks:", JSON.stringify(encoderFallbacks));
                            videoOk = videoOk && encoderFallbacks.length === 1 && encoderFallbacks[0] === VIDEO;
                        }
                        if (SWITCH_CODEC) {
                            const after = framesAtCodecSwitch === null ? 0 : video.frames - framesAtCodecSwitch;
                            log("codec switch:", JSON.stringify({ framesBefore: framesAtCodecSwitch, framesAfter: after }));
                            videoOk = videoOk && framesAtCodecSwitch > 0 && after >= 10;
                        }
                        if (TUNING) {
                            const after = framesAtTuning === null ? 0 : video.frames - framesAtTuning;
                            log("tuning:", JSON.stringify({ framesBefore: framesAtTuning, framesAfter: after }));
                            videoOk = videoOk && framesAtTuning > 0 && after >= 10;
                        }
                        if (SWITCH_CAMERA) {
                            log("camera switch:", cameraSwitchedMs === null ? "not sent" : `${cameraSwitchedMs} ms`);
                            videoOk = videoOk && cameraSwitchedMs !== null && cameraSwitchedMs < 1500;
                        }
                        if (WATCH_RESOURCES) {
                            receiveResources.push(sampleResources());
                            log("resource samples:", JSON.stringify(receiveResources));
                        }
                        const expectDmaBuf = process.env.VESKTOP_MEDIA_TEST_DMA_BUF;
                        const expectReadback = process.env.VESKTOP_MEDIA_TEST_READBACK;
                        if (expectReadback) {
                            const backends = voice.getVideoPipelineCapabilities().decoderBackends.filter(b => b.codec === RECV_VIDEO);
                            log("decoder capability observations:", JSON.stringify(backends));
                            const profile = process.env.VESKTOP_MEDIA_TEST_PROFILE;
                            const bitDepth = expectReadback === "nv12" ? 8 : 10;
                            const sizes = RESIZE_RECEIVE ? ["320x240", SECOND_SIZE] : ["320x240"];
                            videoOk = videoOk && backends.length > 0 && (expectReadback === "none" ?
                                backends.every(b => b.sessionsWithFrame === 0 && b.observedReadbackFormats.length === 0 && b.observedModes?.length === 0) :
                                backends.some(b => b.sessionsWithFrame > 0 && b.observedReadbackFormats.includes(expectReadback) &&
                                    (!profile || sizes.every(size => b.observedModes?.some(mode =>
                                        mode.profileId === Number(profile) && `${mode.width}x${mode.height}` === size &&
                                        mode.pixelFormat === expectReadback && mode.bitDepth === bitDepth)))));
                        }
                        if (expectDmaBuf) {
                            const caps = voice.getVideoPipelineCapabilities();
                            const backend = caps.decoderBackends.find(b => b.backend === expectDmaBuf && b.codec === RECV_VIDEO);
                            log("DMA-BUF export probe:", JSON.stringify(backend));
                            videoOk = videoOk && backend?.dmaBufExportProbes > 0 && backend?.dmaBufExports > 0;
                        }
                        if (SCREEN_NODE && process.env.VESKTOP_MEDIA_TEST_EGL_DECLARATIONS === "1") {
                            const modes = voice.getVideoPipelineCapabilities().eglCaptureModes;
                            log("EGL capture modes:", JSON.stringify(modes));
                            videoOk = videoOk && modes.some(mode =>
                                mode.fourcc === 0x34325258 && /^0x[0-9a-f]{16}$/.test(mode.modifier) &&
                                typeof mode.externalOnly === "boolean" && !mode.frameRead);
                        }
                        const expectedEncoder = process.env.VESKTOP_MEDIA_TEST_ENCODER_MODES;
                        if (expectedEncoder) {
                            const modes = voice.getVideoPipelineCapabilities().observedEncoderModes;
                            log("observed encoder modes:", JSON.stringify(modes));
                            videoOk = videoOk && [[640, 360], [1280, 720]].every(([width, height]) => modes.some(mode =>
                                mode.codec === VIDEO && mode.backend === expectedEncoder && mode.width === width &&
                                mode.height === height && mode.configuredFps === 30 && mode.inputFormat === "i420"));
                        }
                        if (fullscreenMarker) videoOk = fullscreenMarker.verify() && videoOk;
                        if (args.includes("--stream-sync")) {
                            const trace = fs.readFileSync(path.join(workDir, "vesktop_media.log"), "utf8");
                            if (!/receiver AV sync 0.*receiver AV sync 1.*receiver AV sync 0/s.test(trace) ||
                                !/audio send stream: [^\n]*dtx 1.*audio send stream: [^\n]*dtx 0/s.test(trace)) {
                                log("Missing receiver AV sync or Opus DTX transition");
                                videoOk = false;
                            }
                        }
                        log("native logs in", workDir);
                        if (!NO_DESTROY) conn.destroy();
                        // a stream connection sends no microphone, only soundshare
                        const speaking = VAD_THRESHOLD < 0 && !SCREEN_NODE && !GOLIVE_CAMERA;
                        const ok = videoOk && counts.decryptFail === 0 && (speaking ? inbound?.packetsReceived > 0 : true);
                        setTimeout(() => {
                            if (WATCH_RESOURCES && !NO_DESTROY) log("resources after destroy:", JSON.stringify(sampleResources()));
                            process.exit(ok ? 0 : 1);
                        }, 300);
                    });
                }, SECONDS * 1000);
            });
        }
    );
});

setTimeout(() => {
    log("timeout");
    process.exit(1);
}, (SECONDS + 15) * 1000);
