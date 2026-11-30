#include "video/frame_source.h"

#include <api/video/i420_buffer.h>
#include <api/video/video_adapter.h>
#include <rtc_base/time_utils.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string_view>

#include "common/log.h"
#include "video/video_sinks.h"

namespace vv {

FrameSource::FrameSource(bool screencast, std::string name)
    : screencast_(screencast), name_(std::move(name)), scaleTiming_([] {
          const char* value = std::getenv("VESKTOP_MEDIA_SCALE_TIMING");
          return value && std::string_view(value) == "1";
      }())
{
    if (screencast_) repeater_ = std::thread([this] { RepeatLoop(); });
}

FrameSource::~FrameSource()
{
    {
        std::lock_guard lock(repeatMutex_);
        stop_ = true;
    }
    repeatCv_.notify_all();
    if (repeater_.joinable()) repeater_.join();
    if (scaleTiming_ && (scaleCalls_ || scaleCacheHits_))
        VV_LOGI("video", "source scaling %s: scaled=%llu reused=%llu outputBytes=%llu scaleUs=%lld",
                name_.c_str(), static_cast<unsigned long long>(scaleCalls_), static_cast<unsigned long long>(scaleCacheHits_),
                static_cast<unsigned long long>(scaleBytes_), static_cast<long long>(scaleUs_));
}

void FrameSource::RepeatLoop()
{
    std::unique_lock lock(repeatMutex_);
    while (!stop_) {
        int64_t interval = 1'000'000 / std::max(1, fps_.load());
        int64_t due = lastUs_ + interval;
        int64_t now = webrtc::TimeMicros();
        if (!last_ || now < due) {
            repeatCv_.wait_for(lock, std::chrono::microseconds(last_ ? due - now : interval));
            continue;
        }
        // on the capture's clock (the last frame's timestamp plus the time since), whatever clock a capturer stamps with
        auto frame = *last_;
        lastTimestampUs_ += now - lastUs_;
        frame.set_timestamp_us(lastTimestampUs_);
        lastUs_ = now;
        lock.unlock();
        Deliver(frame); // not to the previews: they show the capture
        lock.lock();
    }
}

void FrameSource::SetPreviewStreamId(const std::string& id)
{
    std::lock_guard lock(previewMutex_);
    previewStreamId_ = id;
}

void FrameSource::SetStreamPreviewId(const std::string& id)
{
    std::lock_guard lock(previewMutex_);
    streamPreviewId_ = id;
}

void FrameSource::SetOutputFormat(int width, int height, int fps)
{
    // only the pixel count and the rate: an aspect ratio would make the adapter crop the frame
    std::optional<int> pixels;
    if (width > 0 && height > 0) pixels = width * height;
    video_adapter()->OnOutputFormatRequest(std::nullopt, pixels, fps > 0 ? std::optional<int>(fps) : std::nullopt);
    fps_ = fps > 0 ? fps : 30;
}

void FrameSource::PushFrame(const webrtc::VideoFrame& frame)
{
    if (++frames_ % 300 == 1) VV_LOGI("camera", "%s: %llu frames captured (%dx%d)", name_.c_str(), static_cast<unsigned long long>(frames_.load()), frame.width(), frame.height());
    lastWidth_ = frame.width();
    lastHeight_ = frame.height();

    std::string preview, streamPreview;
    {
        std::lock_guard lock(previewMutex_);
        preview = previewStreamId_;
        streamPreview = streamPreviewId_;
    }
    if (!preview.empty()) VideoSinks::Get().Deliver(preview, frame, true);
    if (!streamPreview.empty() && streamPreview != preview) VideoSinks::Get().Deliver(streamPreview, frame, true);

    if (screencast_) {
        std::lock_guard lock(repeatMutex_);
        last_ = frame;
        lastUs_ = webrtc::TimeMicros();
        lastTimestampUs_ = frame.timestamp_us() ? frame.timestamp_us() : lastUs_;
    }
    Deliver(frame);
}

void FrameSource::Deliver(const webrtc::VideoFrame& frame)
{
    std::lock_guard lock(deliverMutex_);
    int64_t timeUs = frame.timestamp_us() ? frame.timestamp_us() : webrtc::TimeMicros();
    // libwebrtc drops a frame whose timestamp (in ms) is not after the previous one's
    timeUs = std::max(timeUs, lastDeliveredUs_ + 1000);
    lastDeliveredUs_ = timeUs;
    int outWidth, outHeight, cropWidth, cropHeight, cropX, cropY;
    if (!AdaptFrame(frame.width(), frame.height(), timeUs, &outWidth, &outHeight, &cropWidth, &cropHeight, &cropX, &cropY))
        return; // dropped to meet the requested frame rate

    if (outWidth == frame.width() && outHeight == frame.height() && cropWidth == frame.width() &&
        cropHeight == frame.height() && cropX == 0 && cropY == 0) {
        lastScaleInput_ = nullptr;
        lastScaled_ = nullptr;
        auto copy = frame;
        copy.set_timestamp_us(timeUs);
        OnFrame(copy);
        return;
    }
    const auto input = frame.video_frame_buffer();
    const std::array geometry{outWidth, outHeight, cropX, cropY, cropWidth, cropHeight};
    webrtc::scoped_refptr<webrtc::VideoFrameBuffer> scaled;
    if (screencast_ && lastScaleInput_ == input && lastScaleGeometry_ == geometry) {
        scaled = lastScaled_;
        if (scaleTiming_) ++scaleCacheHits_;
    } else {
        const auto start = scaleTiming_ ? webrtc::TimeMicros() : 0;
        if (input->type() == webrtc::VideoFrameBuffer::Type::kNative) {
            scaled = input->CropAndScale(cropX, cropY, cropWidth, cropHeight, outWidth, outHeight);
            if (!scaled) return;
        } else {
            auto i420 = input->ToI420();
            if (!i420) return;
            auto result = webrtc::I420Buffer::Create(outWidth, outHeight);
            result->CropAndScaleFrom(*i420, cropX, cropY, cropWidth, cropHeight);
            scaled = result;
        }
        if (screencast_) {
            lastScaleInput_ = input;
            lastScaleGeometry_ = geometry;
            lastScaled_ = scaled;
        }
        if (scaleTiming_) {
            ++scaleCalls_;
            scaleUs_ += webrtc::TimeMicros() - start;
            if (scaled->type() != webrtc::VideoFrameBuffer::Type::kNative)
                scaleBytes_ += static_cast<uint64_t>(outWidth) * outHeight +
                               2ULL * ((outWidth + 1) / 2) * ((outHeight + 1) / 2);
        }
    }
    OnFrame(webrtc::VideoFrame::Builder()
                .set_video_frame_buffer(scaled)
                .set_rotation(frame.rotation())
                .set_timestamp_us(timeUs)
                .build());
}

} // namespace vv
