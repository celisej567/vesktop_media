# 6. Video receive

Code: `UpdateVideoStreams` in `src/connection/connection.cc`, `src/video/decoder_factory.cc`, `src/video/ffmpeg.cc`,
`src/video/video_sinks.cc`, and on Vesktop's side `hookVideoSinks` in `src/preload/discordVoice.ts`.

## Receive streams

`mergeUsers` gives a remote user's video ssrcs (`videoSsrcs`, one per layer the SFU sends us; RTX = ssrc + 1).
For each one the worker creates a `VideoReceiveStream` with every decoder from `videoDecoders` (payload type, RTX
payload type, codec parameters), NACK with 1 s of history, PLI for key frame requests, the user's `FrameDecryptor`
and the user's sync group (lip sync with their audio).

* `setDisableLocalVideo(user, true)` destroys the user's video streams (nothing is decoded for a hidden video);
  `false` creates them again.
* New `videoDecoders` recreate the streams whose decoders changed.
* An ssrc that disappears from a user is forgotten, and JS hears that the stream ended (the video callback with
  ssrc 0).

**Frame decryption is forced on.** libwebrtc runs a video stream's frame decryptor only when frame encryption is
required (`crypto_options.sframe.require_frame_encryption`); otherwise DAVE frames would reach the decoder
encrypted. `FrameDecryptor` passes frames through unchanged while DAVE is off, so requiring it costs nothing.

**The key frame watchdog.** A receive stream created after the sender's last key frame (a late join, or a stream
recreated by `setDisableLocalVideo`) shows nothing until the next key frame, and libwebrtc does not ask for one while
nothing has been decrypted yet (a consequence of the required frame encryption). Each stream therefore requests a key
frame every second until its first frame is rendered, and logs what it has received in the meantime. From the
first frame on, the same task logs the stream's quality every 5 s (resolution, bitrate, frame rates, average QP,
losses, [09](09-diagnostics.md)). The FFmpeg decoder reads each frame's QP from its slice headers with libwebrtc's
H.264 / H.265 bitstream parsers (FFmpeg does not hand it out); libvpx and dav1d report it themselves.

## Callbacks

* **video**: on the first RTP packet of an ssrc, `(userId, ssrc, streamId, …)`; the stream id is the ssrc as a
  string. JS then attaches a sink to that id. An ssrc without a packet 2 s after its stream was created is
  reported as well, unless another ssrc of the same user already was. Go Live asks the SFU for a stream
  (`GoLiveQualityManager`, op 15) with the pixel count of the element that shows it, and that element exists only
  once JS has a stream id. A streamer who stops and starts again on a stream connection that stays open gets a new
  ssrc, and the SFU sends no packets for it until it is reported. Its audio arrives regardless.
* **first frame**: when the first decoded frame is rendered, with the size in the log.
* For our own user the same callback carries the self video report ([05](05-video-send.md)).

## Decoders

| Codec | Decoder |
|---|---|
| VP8 | libvpx (libwebrtc) |
| VP9 | libvpx (libwebrtc) |
| AV1 | dav1d (libwebrtc) |
| H.264 | FFmpeg |
| H.265 | FFmpeg |

FFmpeg for decoding is looked up in this order (`ApiFor`): our `libvesktop_ffmpeg.so`, then Electron's libffmpeg
(already in the process, has H.264 but no HEVC), then a system libavcodec 58 to 63, only for what is still missing.
Decoders are found by **name** (`h264`, `hevc`), not by codec id: the ids are not stable across FFmpeg versions (173
is HEVC in FFmpeg 4 and another codec in later ones). The decoder uses slice threads (frame threads add a frame of
latency) and `low_delay`.

The bundled decoder can use a GPU per incoming stream. On Linux it attempts CUDA/NVDEC and VA-API. The Windows
bundle attempts D3D11VA and CUDA. Device initialization and the first successful download are logged separately.
Small or unknown resolutions start in software. Automatic mode keeps video up to 720p around 30 fps
on software, using the RTP clock. Above 720p or at higher rates above 320×240, it can try hardware once at a
keyframe. Set `VESKTOP_MEDIA_DECODER=software` to disable this or `VESKTOP_MEDIA_DECODER=hardware` to try hardware at
configuration. A hardware error opens a software decoder for the same codec, resuming from a keyframe.
Decoded surfaces are downloaded before delivery. Compatible CPU I420 planes can be shared with libwebrtc by
retaining a reference to the AVFrame.

## Frame sinks: from the decoder to the screen

```
decoder → RemoteVideoSink → VideoSinks::Deliver(streamId)
                               ├─ packed I420 → VideoFrame("I420")
                               └─ ImageData  → VideoFrame("RGBX") for a direct sink using RGBA
                                                         ↓
                                renderer → MediaStreamTrackGenerator → MediaStream
```

* `VideoSinks` keeps one frame in flight per stream id. The consumer returns credit with
  `signalVideoOutputSinkReady(streamId)`. A busy renderer leads to dropped frames.
* `setVideoOutputSink` still produces RGBA ImageData for `getNextVideoOutputFrame`, previews and screenshots.
* Vesktop's preload uses `setPlanarVideoOutputSink` when only the direct sink is attached. The callback
  receives packed I420 or NV12 with an explicit `format`, in a JS-owned typed array. Compatible NV12 surfaces
  keep their Y and interleaved UV planes through delivery. If Chromium rejects NV12, the preload re-registers
  that sink with `setI420VideoOutputSink`, then switches to RGBA if I420 fails.
* On Linux, `VESKTOP_MEDIA_PROBE_DMABUF=1` probes VA-API DMA-BUF export on the first surface of each incoming
  hardware decoder session. The probe logs the descriptor format and modifier and releases its fds. It leaves the
  frame on the regular CPU delivery path. `getVideoPipelineCapabilities()` reports the probe and success counters.
* The same API reports `observedReadbackFormats` for each codec and hardware backend. The list starts empty and
  records successful readback formats before sink conversion, for example `p010le` even when the sink receives I420.
* The main world feeds VideoFrames to MediaStreamTrackGenerator and limits the pending writes. Camera and
  desktop previews use the camera guid or stream SSRC as the sink id.

With `VESKTOP_MEDIA_DECODER_TIMING=1`, the decoder logs aggregate time and call counts when a backend closes.
`send` covers FFmpeg packet submission. `receive` covers frame retrieval, including the CPU transfer and any
enabled DMA-BUF probe on a hardware backend. `wrap` covers constructing the libwebrtc buffer, including format
conversion if needed. The log excludes JS delivery and Chromium rendering.
