#pragma once

#include <api/video/video_frame_buffer.h>

#include <memory>
#include <mutex>
#include <string_view>

namespace vv {

bool CudaCaptureEnabled();
void SetCapturePipelineMode(std::string_view mode);
const char* GetCapturePipelineMode();
class CudaScaler;

class CudaNv12Buffer : public webrtc::VideoFrameBuffer {
public:
    CudaNv12Buffer(void* frame, int width, int height, std::shared_ptr<CudaScaler> scaler);
    ~CudaNv12Buffer() override;
    Type type() const override { return Type::kNative; }
    int width() const override { return width_; }
    int height() const override { return height_; }
    webrtc::scoped_refptr<webrtc::I420BufferInterface> ToI420() override;
    webrtc::scoped_refptr<webrtc::I420BufferInterface> ToI420ForInspection() override;
    webrtc::scoped_refptr<webrtc::I420BufferInterface> ToI420ForSink();
    webrtc::scoped_refptr<webrtc::VideoFrameBuffer> CropAndScale(
        int x, int y, int width, int height, int outWidth, int outHeight) override;
    void* Pool() const;
    const void* PoolId() const;
    int Send(void* ctx, int64_t pts, bool key) const;

private:
    enum class Readback { General, Inspection, Sink, Scale };
    webrtc::scoped_refptr<webrtc::I420BufferInterface> ReadI420(Readback reason);
    friend class CudaScaler;
    void* const frame_;
    const int width_, height_;
    const std::shared_ptr<CudaScaler> scaler_;
    std::mutex mutex_;
    webrtc::scoped_refptr<webrtc::I420BufferInterface> cpu_;
};

class CudaCapture {
public:
    ~CudaCapture();
    bool Bind(unsigned texture, int width, int height);
    void Unbind();
    void Reset();
    webrtc::scoped_refptr<CudaNv12Buffer> Copy();
    webrtc::scoped_refptr<CudaNv12Buffer> TestFrame(int width, int height, unsigned luma);

private:
    bool OpenPool(int width, int height);
    std::shared_ptr<CudaScaler> scaler_;
    void* device_ = nullptr;
    void* pool_ = nullptr;
    void* atlas_ = nullptr;
    int width_ = 0, height_ = 0;
};

} // namespace vv
