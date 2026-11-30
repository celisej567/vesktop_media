#ifndef _WIN32
#include "video/cuda_nv12.h"
#endif

#include "video/video_sinks.h"

#include <api/video/i420_buffer.h>
#include <libyuv/convert_argb.h>
#include <libyuv/planar_functions.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string_view>

#include "common/log.h"
#include <vector>

namespace vv {

VideoSinks& VideoSinks::Get()
{
    static auto* sinks = new VideoSinks();
    return *sinks;
}

void VideoSinks::SetAllocator(const Napi::Value& fn)
{
    auto state = CurrentEnvState(fn.Env());
    if (state->closing) return;
    auto& allocator = state->videoAllocator;
    allocator.Reset();
    if (fn.IsFunction()) allocator = Napi::Persistent(fn.As<Napi::Function>());
}

void VideoSinks::SetObserver(std::function<void(const std::string&, bool)> observer)
{
    std::lock_guard lock(mutex_);
    observer_ = std::move(observer);
}

void VideoSinks::SetSink(const std::string& streamId, JsCallbackPtr cb, Format format, bool deliverHiddenPreview)
{
    bool attached = cb != nullptr, changed;
    std::function<void(const std::string&, bool)> observer;
    {
        std::lock_guard lock(mutex_);
        changed = attached != (sinks_.count(streamId) != 0);
        if (cb) sinks_[streamId] = Sink{std::move(cb), format, deliverHiddenPreview};
        else sinks_.erase(streamId);
        observer = observer_;
    }
    if (changed && observer) observer(streamId, attached);
}

void VideoSinks::SignalReady(const std::string& streamId)
{
    std::lock_guard lock(mutex_);
    if (auto it = sinks_.find(streamId); it != sinks_.end()) it->second.ready = true;
}

bool VideoSinks::HasSink(const std::string& streamId) const
{
    std::lock_guard lock(mutex_);
    return sinks_.count(streamId) != 0;
}

std::optional<VideoSinks::Stats> VideoSinks::GetStats(const std::string& streamId) const
{
    std::lock_guard lock(mutex_);
    auto it = sinks_.find(streamId);
    if (it == sinks_.end()) return std::nullopt;
    return it->second.stats;
}

void VideoSinks::SetLocalPreviewVisible(bool visible)
{
    std::lock_guard lock(mutex_);
    if (localPreviewVisible_ == visible) return;
    localPreviewVisible_ = visible;
    VV_LOGI("video", "local preview visibility: %s", visible ? "visible" : "hidden");
}

void VideoSinks::Deliver(const std::string& streamId, const webrtc::VideoFrame& frame, bool localPreview)
{
    JsCallbackPtr cb;
    Format format;
    {
        std::lock_guard lock(mutex_);
        auto it = sinks_.find(streamId);
        if (it == sinks_.end() || (localPreview && !localPreviewVisible_ && !it->second.deliverHiddenPreview)) return;
        if (!it->second.ready) {
            if (++it->second.stats.backpressure % 300 == 1)
                VV_LOGI("video", "sink %s: waiting for signalVideoOutputSinkReady, %llu frames dropped", streamId.c_str(),
                        static_cast<unsigned long long>(it->second.stats.backpressure));
            return;
        }
        it->second.ready = false;
        cb = it->second.cb;
        format = it->second.format;
    }
    using Clock = std::chrono::steady_clock;
    static const bool timing = [] {
        const char* value = std::getenv("VESKTOP_MEDIA_SINK_TIMING");
        return value && std::string_view(value) == "1";
    }();
    const auto start = timing ? Clock::now() : Clock::time_point{};
    // Attribute a preparation result only to the callback that reserved the slot.
    auto finishPreparation = [this, streamId, callback = std::weak_ptr<JsCallback>(cb), start](bool succeeded, size_t payloadBytes = 0, size_t rgbaBytes = 0) {
        if (succeeded && !timing) return;
        const auto elapsed = succeeded ?
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count() : 0;
        std::lock_guard lock(mutex_);
        if (auto it = sinks_.find(streamId); it != sinks_.end() && it->second.cb == callback.lock()) {
            if (succeeded) {
                auto& stats = it->second.stats;
                ++stats.timedFrames;
                stats.jsPayloadBytes += payloadBytes;
                stats.intermediateRgbaBytes += rgbaBytes;
                stats.preparationTotalUs += elapsed;
                stats.preparationMaxUs = std::max(stats.preparationMaxUs, static_cast<uint64_t>(elapsed));
            } else {
                it->second.ready = true;
                ++it->second.stats.preparationFailed;
            }
        }
    };
    try {
        auto source = frame.video_frame_buffer();
        const bool nv12 = format == Format::Planar && source->type() == webrtc::VideoFrameBuffer::Type::kNV12;
        webrtc::scoped_refptr<webrtc::I420BufferInterface> i420;
        if (!nv12) {
#ifndef _WIN32
            if (auto* cuda = dynamic_cast<CudaNv12Buffer*>(source.get()))
                i420 = cuda->ToI420ForSink();
            else
#endif
                i420 = source->ToI420();
        }
        if (!nv12 && !i420) {
            finishPreparation(false);
            return;
        }
        const int w = source->width(), h = source->height();
        if (format != Format::Rgba) {
            auto timestamp = frame.timestamp_us();
            auto rtpTimestamp = frame.rtp_timestamp();
            if (!cb->Call([source = nv12 ? source : nullptr, i420, w, h, timestamp, rtpTimestamp, finishPreparation, format, nv12](Napi::Env env) {
                try {
                    const int cw = w / 2 + w % 2, ch = h / 2 + h % 2;
                    const size_t ySize = static_cast<size_t>(w) * h;
                    const size_t uvSize = static_cast<size_t>(cw) * ch;
                    auto data = Napi::Uint8Array::New(env, ySize + 2 * uvSize);
                    auto* dst = data.Data();
                    if (nv12) {
                        const auto* buffer = source->GetNV12();
                        libyuv::CopyPlane(buffer->DataY(), buffer->StrideY(), dst, w, w, h);
                        libyuv::CopyPlane(buffer->DataUV(), buffer->StrideUV(), dst + ySize, 2 * cw, 2 * cw, ch);
                    } else {
                        libyuv::CopyPlane(i420->DataY(), i420->StrideY(), dst, w, w, h);
                        libyuv::CopyPlane(i420->DataU(), i420->StrideU(), dst + ySize, cw, cw, ch);
                        libyuv::CopyPlane(i420->DataV(), i420->StrideV(), dst + ySize + uvSize, cw, cw, ch);
                    }
                    auto image = Napi::Object::New(env);
                    image.Set("width", w);
                    image.Set("height", h);
                    image.Set("timestamp", Napi::Number::New(env, timestamp));
                    if (timing) image.Set("rtpTimestamp", rtpTimestamp);
                    image.Set("data", data);
                    if (format == Format::Planar) image.Set("format", nv12 ? "NV12" : "I420");
                    JsCallback::Args args{image};
                    finishPreparation(true, data.ByteLength());
                    return args;
                } catch (...) {
                    finishPreparation(false);
                    throw;
                }
            })) finishPreparation(false);
            return;
        }
        auto rgba = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(w) * h * 4);
        // libyuv "ABGR" is R, G, B, A in memory = ImageData's RGBA.
        if (libyuv::I420ToABGR(i420->DataY(), i420->StrideY(), i420->DataU(), i420->StrideU(), i420->DataV(),
                             i420->StrideV(), rgba->data(), w * 4, w, h) != 0) {
            finishPreparation(false);
            return;
        }
        if (!cb->Call([rgba, w, h, finishPreparation](Napi::Env env) {
            try {
                Napi::Value image;
                auto state = CurrentEnvState(env);
                if (!state->closing && !state->videoAllocator.IsEmpty())
                    image = state->videoAllocator.Call({Napi::Number::New(env, w), Napi::Number::New(env, h)});
                Napi::Value data = image.IsObject() ? image.As<Napi::Object>().Get("data") : env.Undefined();
                if (data.IsTypedArray() && data.As<Napi::TypedArray>().ByteLength() == rgba->size()) {
                    auto ta = data.As<Napi::TypedArray>();
                    memcpy(static_cast<uint8_t*>(ta.ArrayBuffer().Data()) + ta.ByteOffset(), rgba->data(), rgba->size());
                } else {
                    // no allocator (plain Node): an ImageData-like object
                    auto arr = Napi::TypedArrayOf<uint8_t>::New(env, rgba->size(), napi_uint8_clamped_array);
                    memcpy(arr.Data(), rgba->data(), rgba->size());
                    auto obj = Napi::Object::New(env);
                    obj.Set("width", w);
                    obj.Set("height", h);
                    obj.Set("data", arr);
                    image = obj;
                }
                JsCallback::Args args{image};
                finishPreparation(true, rgba->size(), rgba->size());
                return args;
            } catch (...) {
                finishPreparation(false);
                throw;
            }
        })) {
            finishPreparation(false);
        }
    } catch (const std::exception& error) {
        finishPreparation(false);
        VV_LOGE("video", "sink %s: frame preparation failed: %s", streamId.c_str(), error.what());
    }
}

} // namespace vv
