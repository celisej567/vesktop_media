#include "video/cuda_nv12.h"

#include <api/make_ref_counted.h>
#include <api/video/i420_buffer.h>

#include <atomic>
#include <cstdlib>
#include <map>
#include <utility>
#include <string_view>

#include "common/log.h"
#include "common/platform.h"

namespace vv {
namespace {

struct CudaApi {
    int (*device)(const char*, void**, void**) = nullptr;
    int (*pool)(void*, int, int, void**) = nullptr;
    int (*bind)(void*, unsigned, void**) = nullptr;
    void (*unbind)(void**) = nullptr;
    int (*copy)(void*, void*, void**) = nullptr;
    int (*testFrame)(void*, void*, unsigned, void**) = nullptr;
    int (*createScaler)(void*, void**) = nullptr;
    void (*destroyScaler)(void**) = nullptr;
    int (*scale)(void*, void*, const void*, int, int, int, int, void**) = nullptr;
    void* (*ref)(void*) = nullptr;
    void (*unref)(void**) = nullptr;
    void (*freeFrame)(void**) = nullptr;
    const void* (*framePoolId)(const void*) = nullptr;
    void* (*framePool)(const void*) = nullptr;
    int (*send)(void*, const void*, int64_t, int) = nullptr;
    int (*download)(const void*, uint8_t*, int, uint8_t*, int, uint8_t*, int) = nullptr;

    bool Ready() const { return device && pool && bind && unbind && copy && unref && freeFrame && framePool && framePoolId && send && download; }
};

const CudaApi& Api()
{
    static const CudaApi api = [] {
        CudaApi value;
        if (auto* library = OpenLocalLibrary(VV_LOCAL_LIBRARY("ffmpeg"))) {
#define LOAD(member, name) value.member = reinterpret_cast<decltype(value.member)>(LibrarySymbol(library, #name))
            LOAD(device, av_vesktop_cuda_device_create);
            LOAD(pool, av_vesktop_cuda_pool_create);
            LOAD(bind, av_vesktop_cuda_atlas_register);
            LOAD(unbind, av_vesktop_cuda_atlas_destroy);
            LOAD(copy, av_vesktop_cuda_atlas_copy);
            LOAD(testFrame, av_vesktop_cuda_test_frame);
            LOAD(createScaler, av_vesktop_cuda_scaler_create);
            LOAD(destroyScaler, av_vesktop_cuda_scaler_destroy);
            LOAD(scale, av_vesktop_cuda_scale);
            LOAD(ref, av_buffer_ref);
            LOAD(unref, av_buffer_unref);
            LOAD(freeFrame, av_frame_free);
            LOAD(framePool, av_vesktop_cuda_frame_pool);
            LOAD(framePoolId, av_vesktop_cuda_frame_pool_id);
            LOAD(send, av_vesktop_cuda_send);
            LOAD(download, av_vesktop_cuda_download_i420);
#undef LOAD
        }
        return value;
    }();
    return api;
}

} // namespace

class CudaScaler {
public:
    explicit CudaScaler(void* device)
    {
        const auto& api = Api();
        if (api.createScaler && api.destroyScaler && api.scale && api.ref)
            device_ = api.ref(device);
        if (device_) api.createScaler(device_, &scaler_);
    }

    ~CudaScaler()
    {
        if (captured_) {
            VV_LOGI("video", "CUDA capture totals: frames=%llu scaled=%llu I420 readbacks=%llu requested readback bytes=%llu sink=%llu inspection=%llu scale=%llu general=%llu",
                    static_cast<unsigned long long>(captured_.load()), static_cast<unsigned long long>(scaled_.load()),
                    static_cast<unsigned long long>(readbacks_.load()), static_cast<unsigned long long>(readbackBytes_.load()),
                    static_cast<unsigned long long>(readbackReasons_[2].load()),
                    static_cast<unsigned long long>(readbackReasons_[1].load()),
                    static_cast<unsigned long long>(readbackReasons_[3].load()),
                    static_cast<unsigned long long>(readbackReasons_[0].load()));
        }
        for (auto& [size, pool] : pools_) Api().unref(&pool);
        if (scaler_) Api().destroyScaler(&scaler_);
        if (device_) Api().unref(&device_);
    }

    void* TestFrame(void* pool, unsigned luma) const
    {
        void* frame = nullptr;
        if (!scaler_ || !Api().testFrame || Api().testFrame(scaler_, pool, luma, &frame) < 0) return nullptr;
        return frame;
    }

    void CountCapture() { captured_.fetch_add(1, std::memory_order_relaxed); }
    void CountReadback(int width, int height, CudaNv12Buffer::Readback reason)
    {
        readbackReasons_[static_cast<unsigned>(reason)].fetch_add(1, std::memory_order_relaxed);
        readbacks_.fetch_add(1, std::memory_order_relaxed);
        readbackBytes_.fetch_add(static_cast<uint64_t>(width) * height * 3 / 2, std::memory_order_relaxed);
    }

    void* Scale(const void* frame, int x, int y, int width, int height, int outWidth, int outHeight)
    {
        if (!scaler_ || ((outWidth | outHeight) & 1)) return nullptr;
        std::lock_guard lock(mutex_);
        auto size = std::pair{outWidth, outHeight};
        auto it = pools_.find(size);
        if (it == pools_.end()) {
            void* pool = nullptr;
            if (Api().pool(device_, outWidth, outHeight, &pool) < 0) return nullptr;
            if (pools_.size() == 8) {
                auto evict = pools_.begin();
                Api().unref(&evict->second);
                pools_.erase(evict);
            }
            it = pools_.emplace(size, pool).first;
        }
        void* output = nullptr;
        if (Api().scale(scaler_, it->second, frame, x, y, width, height, &output) < 0) return nullptr;
        scaled_.fetch_add(1, std::memory_order_relaxed);
        return output;
    }

private:
    void* device_ = nullptr;
    void* scaler_ = nullptr;
    std::mutex mutex_;
    std::map<std::pair<int, int>, void*> pools_;
    std::atomic<uint64_t> readbackReasons_[4]{};
    std::atomic<uint64_t> captured_{0}, scaled_{0}, readbacks_{0}, readbackBytes_{0};
};

namespace {
enum class CapturePipelineMode { Default, Auto, Hybrid, GpuResident };
std::atomic<CapturePipelineMode> capturePipelineMode{CapturePipelineMode::Default};

CapturePipelineMode EffectiveCapturePipelineMode()
{
    const auto mode = capturePipelineMode.load();
    if (mode != CapturePipelineMode::Default) return mode;
    const char* value = std::getenv("VESKTOP_MEDIA_CUDA_CAPTURE");
    return value && std::string_view(value) == "1" ? CapturePipelineMode::GpuResident : CapturePipelineMode::Hybrid;
}
}

void SetCapturePipelineMode(std::string_view mode)
{
    if (mode == "hybrid") capturePipelineMode = CapturePipelineMode::Hybrid;
    else if (mode == "gpu-resident") capturePipelineMode = CapturePipelineMode::GpuResident;
    else if (mode == "auto") capturePipelineMode = CapturePipelineMode::Auto;
}

const char* GetCapturePipelineMode()
{
    const auto mode = EffectiveCapturePipelineMode();
    if (mode == CapturePipelineMode::Auto) return "auto";
    if (mode == CapturePipelineMode::GpuResident) return "gpu-resident";
    return "hybrid";
}

bool CudaCaptureEnabled()
{
    return EffectiveCapturePipelineMode() != CapturePipelineMode::Hybrid && Api().Ready();
}

CudaNv12Buffer::CudaNv12Buffer(void* frame, int width, int height, std::shared_ptr<CudaScaler> scaler)
    : frame_(frame), width_(width), height_(height), scaler_(std::move(scaler)) {}

CudaNv12Buffer::~CudaNv12Buffer()
{
    auto* frame = frame_;
    Api().freeFrame(&frame);
}

webrtc::scoped_refptr<webrtc::I420BufferInterface> CudaNv12Buffer::ToI420()
{
    return ReadI420(Readback::General);
}

webrtc::scoped_refptr<webrtc::I420BufferInterface> CudaNv12Buffer::ToI420ForInspection()
{
    return ReadI420(Readback::Inspection);
}

webrtc::scoped_refptr<webrtc::I420BufferInterface> CudaNv12Buffer::ToI420ForSink()
{
    return ReadI420(Readback::Sink);
}

webrtc::scoped_refptr<webrtc::I420BufferInterface> CudaNv12Buffer::ReadI420(Readback reason)
{
    std::lock_guard lock(mutex_);
    if (cpu_) return cpu_;
    auto buffer = webrtc::I420Buffer::Create(width_, height_);
    if (scaler_) scaler_->CountReadback(width_, height_, reason);
    if (Api().download(frame_, buffer->MutableDataY(), buffer->StrideY(),
                       buffer->MutableDataU(), buffer->StrideU(),
                       buffer->MutableDataV(), buffer->StrideV()) < 0) return nullptr;
    cpu_ = buffer;
    return cpu_;
}

webrtc::scoped_refptr<webrtc::VideoFrameBuffer> CudaNv12Buffer::CropAndScale(
    int x, int y, int width, int height, int outWidth, int outHeight)
{
    if (scaler_) {
        if (void* output = scaler_->Scale(frame_, x, y, width, height, outWidth, outHeight))
            return webrtc::make_ref_counted<CudaNv12Buffer>(output, outWidth, outHeight, scaler_);
    }
    auto i420 = ReadI420(Readback::Scale);
    return i420 ? i420->CropAndScale(x, y, width, height, outWidth, outHeight) : nullptr;
}

void* CudaNv12Buffer::Pool() const { return Api().framePool(frame_); }
const void* CudaNv12Buffer::PoolId() const { return Api().framePoolId(frame_); }
int CudaNv12Buffer::Send(void* ctx, int64_t pts, bool key) const { return Api().send(ctx, frame_, pts, key); }

CudaCapture::~CudaCapture()
{
    Reset();
}

void CudaCapture::Unbind()
{
    if (atlas_) Api().unbind(&atlas_);
    if (pool_) Api().unref(&pool_);
}

void CudaCapture::Reset()
{
    Unbind();
    scaler_.reset();
    if (device_) Api().unref(&device_);
}

bool CudaCapture::OpenPool(int width, int height)
{
    const auto& api = Api();
    void* context = nullptr;
    if ((!device_ && api.device(nullptr, &device_, &context) < 0) ||
        api.pool(device_, width, height, &pool_) < 0) return false;
    if (!scaler_) scaler_ = std::make_shared<CudaScaler>(device_);
    width_ = width;
    height_ = height;
    return true;
}

bool CudaCapture::Bind(unsigned texture, int width, int height)
{
    Unbind();
    if (OpenPool(width, height) && Api().bind(device_, texture, &atlas_) >= 0) return true;
    Unbind();
    return false;
}

webrtc::scoped_refptr<CudaNv12Buffer> CudaCapture::TestFrame(int width, int height, unsigned luma)
{
    if (!pool_ || width != width_ || height != height_) {
        Unbind();
        if (!OpenPool(width, height)) return nullptr;
    }
    void* frame = scaler_->TestFrame(pool_, luma);
    if (!frame) return nullptr;
    scaler_->CountCapture();
    return webrtc::make_ref_counted<CudaNv12Buffer>(frame, width_, height_, scaler_);
}

webrtc::scoped_refptr<CudaNv12Buffer> CudaCapture::Copy()
{
    void* frame = nullptr;
    if (!atlas_ || Api().copy(atlas_, pool_, &frame) < 0) return nullptr;
    if (scaler_) scaler_->CountCapture();
    return webrtc::make_ref_counted<CudaNv12Buffer>(frame, width_, height_, scaler_);
}

} // namespace vv
