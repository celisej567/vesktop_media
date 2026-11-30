// A video source for VideoSendStream (camera or desktop capture). Capturers push frames from any thread;
// the source scales them to what the encoder asks for (sink wants) and also hands them to the JS preview
// sink of its stream id, when one is attached.
//
// A screen source repeats its last frame when no new one came for a frame interval: compositors send frames only when
// something changed, and hardware encoders share the bitrate out per frame at the configured rate, so a few frames a
// second would get a fraction of the bitrate (and a still picture would never sharpen).
#pragma once

#include <api/video/adapted_video_track_source.h>
#include <api/video/video_frame.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace vv {

class FrameSource : public webrtc::AdaptedVideoTrackSource {
public:
    FrameSource(bool screencast, std::string name);
    ~FrameSource() override;

    void PushFrame(const webrtc::VideoFrame& frame);
    // Stream id whose JS sink gets the (unscaled) frames, "" for none
    void SetPreviewStreamId(const std::string& id);
    // A second one: a camera streamed with Go Live also previews as the stream ("" for none)
    void SetStreamPreviewId(const std::string& id);
    // Caps the frame size and rate (encodingVideoWidth / Height / FrameRate), 0 = unlimited
    void SetOutputFormat(int width, int height, int fps);
    void SetCudaConsumer(bool enabled) { cudaConsumer_.store(enabled, std::memory_order_relaxed); }
    bool HasCudaConsumer() const { return cudaConsumer_.load(std::memory_order_relaxed); }
    uint64_t FramesPushed() const { return frames_; }
    int LastWidth() const { return lastWidth_; }
    int LastHeight() const { return lastHeight_; }
    // The output frame rate (encodingVideoFrameRate; 30 until it is set)
    int OutputFps() const { return fps_; }
    const std::string& Name() const { return name_; }

    // VideoTrackSourceInterface
    SourceState state() const override { return kLive; }
    bool remote() const override { return false; }
    bool is_screencast() const override { return screencast_; }
    std::optional<bool> needs_denoising() const override { return std::nullopt; }

private:
    void Deliver(const webrtc::VideoFrame& frame);
    void RepeatLoop();

    const bool screencast_;
    const std::string name_;
    std::mutex previewMutex_;
    std::string previewStreamId_, streamPreviewId_;
    std::atomic<uint64_t> frames_{0};
    std::atomic<bool> cudaConsumer_{false};
    std::atomic<int> lastWidth_{0}, lastHeight_{0};

    std::mutex deliverMutex_;      // the capture and the repeat thread deliver one after the other
    // Repeated frames reuse the scale for the same source buffer and crop.
    webrtc::scoped_refptr<webrtc::VideoFrameBuffer> lastScaleInput_;
    webrtc::scoped_refptr<webrtc::VideoFrameBuffer> lastScaled_;
    std::array<int, 6> lastScaleGeometry_{};
    const bool scaleTiming_;
    uint64_t scaleCalls_ = 0, scaleCacheHits_ = 0, scaleBytes_ = 0;
    int64_t scaleUs_ = 0;
    int64_t lastDeliveredUs_ = 0;  // deliverMutex_: timestamps handed to the encoder strictly increase

    std::atomic<int> fps_{30}; // the output frame rate: the repeat interval of a screen source
    std::mutex repeatMutex_;
    std::condition_variable repeatCv_;
    bool stop_ = false;                     // repeatMutex_
    std::optional<webrtc::VideoFrame> last_; // repeatMutex_
    int64_t lastUs_ = 0;                     // repeatMutex_: when a frame was last delivered
    int64_t lastTimestampUs_ = 0;            // repeatMutex_: its timestamp (the capture's clock)
    std::thread repeater_;
};

} // namespace vv
