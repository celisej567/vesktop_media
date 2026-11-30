// Callback video sinks: decoded frames go to JS as RGBA ImageData, allocated by the
// function given to setImageDataAllocator. One frame in flight per stream: the next one is delivered
// only after signalVideoOutputSinkReady(streamId).
#pragma once

#include <api/video/video_frame.h>

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "common/js.h"

namespace vv {

class VideoSinks {
public:
    static VideoSinks& Get();

    void SetAllocator(const Napi::Value& fn); // JS thread
    enum class Format { Rgba, I420, Planar };
    void SetSink(const std::string& streamId, JsCallbackPtr cb, Format format = Format::Rgba, bool deliverHiddenPreview = true);
    // Told when a stream id gets its first sink or loses its last one (camera preview)
    void SetObserver(std::function<void(const std::string& streamId, bool attached)> observer);
    void SignalReady(const std::string& streamId);
    bool HasSink(const std::string& streamId) const;
    struct Stats {
        uint64_t backpressure = 0;
        uint64_t preparationFailed = 0;
        uint64_t timedFrames = 0;
        uint64_t jsPayloadBytes = 0;
        uint64_t intermediateRgbaBytes = 0;
        uint64_t preparationTotalUs = 0;
        uint64_t preparationMaxUs = 0;
    };
    std::optional<Stats> GetStats(const std::string& streamId) const;
    // any thread
    void Deliver(const std::string& streamId, const webrtc::VideoFrame& frame, bool localPreview = false);
    void SetLocalPreviewVisible(bool visible);

private:
    struct Sink {
        JsCallbackPtr cb;
        Format format = Format::Rgba;
        bool deliverHiddenPreview = true;
        bool ready = true;
        Stats stats;
    };
    mutable std::mutex mutex_;
    std::map<std::string, Sink> sinks_;
    bool localPreviewVisible_ = true;
    std::function<void(const std::string&, bool)> observer_;

};

} // namespace vv
