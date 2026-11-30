// Linked into libvesktop_ffmpeg.so (scripts/build-ffmpeg.sh) and compiled against its FFmpeg headers: the hardware
// frame plumbing VA-API encoding needs. vesktop_media uses FFmpeg through dlsym without its headers, and the
// VA-API encoders take frames in GPU surfaces only (AV_PIX_FMT_VAAPI). Exported with the av_ prefix (the library's
// version script exports av_* only).
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <ffnvcodec/dynlink_cuda.h>
#include <libavutil/hwcontext_cuda.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/pixfmt.h>

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include "cuda_nv12_scale_ptx.h"

// Makes `ctx` a VA-API encoder of width x height on `device` (a DRM render node; NULL = libva's default): a device,
// a pool of NV12 surfaces, pix_fmt VAAPI. Before avcodec_open2. The driver's vendor string goes to `vendor` (for the
// log). 0 or a negative AVERROR
int av_vesktop_vaapi_open(AVCodecContext* ctx, int width, int height, const char* device, char* vendor, int vendorSize)
{
    AVBufferRef* dev = NULL;
    int rc = av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_VAAPI, device, NULL, 0);
    if (rc < 0) return rc;
    if (vendor && vendorSize > 0) {
        AVVAAPIDeviceContext* hw = ((AVHWDeviceContext*)dev->data)->hwctx;
        const char* v = vaQueryVendorString(hw->display);
        snprintf(vendor, vendorSize, "%s", v ? v : "unknown");
    }
    AVBufferRef* frames = av_hwframe_ctx_alloc(dev);
    av_buffer_unref(&dev);
    if (!frames) return AVERROR(ENOMEM);
    AVHWFramesContext* fc = (AVHWFramesContext*)frames->data;
    fc->format = AV_PIX_FMT_VAAPI;
    fc->sw_format = AV_PIX_FMT_NV12;
    fc->width = width;
    fc->height = height;
    fc->initial_pool_size = 8;
    if ((rc = av_hwframe_ctx_init(frames)) < 0) {
        av_buffer_unref(&frames);
        return rc;
    }
    av_buffer_unref(&ctx->hw_frames_ctx);
    ctx->hw_frames_ctx = frames;
    ctx->pix_fmt = AV_PIX_FMT_VAAPI;
    ctx->sw_pix_fmt = AV_PIX_FMT_NV12;
    return 0;
}

// Sends a YUV 4:2:0 frame (pts, pict_type and size set) to a VA-API encoder: interleaved into NV12, uploaded into a
// surface of the pool, sent. As avcodec_send_frame
int av_vesktop_vaapi_send(AVCodecContext* ctx, const AVFrame* src)
{
    if (!src) return avcodec_send_frame(ctx, NULL);
    AVFrame* nv12 = av_frame_alloc();
    AVFrame* hw = av_frame_alloc();
    int rc = AVERROR(ENOMEM);
    if (!nv12 || !hw) goto end;
    nv12->format = AV_PIX_FMT_NV12;
    nv12->width = src->width;
    nv12->height = src->height;
    if ((rc = av_frame_get_buffer(nv12, 0)) < 0) goto end;
    for (int y = 0; y < src->height; y++)
        memcpy(nv12->data[0] + y * nv12->linesize[0], src->data[0] + y * src->linesize[0], src->width);
    for (int y = 0; y < src->height / 2; y++) {
        const uint8_t* u = src->data[1] + y * src->linesize[1];
        const uint8_t* v = src->data[2] + y * src->linesize[2];
        uint8_t* uv = nv12->data[1] + y * nv12->linesize[1];
        for (int x = 0; x < src->width / 2; x++) {
            uv[2 * x] = u[x];
            uv[2 * x + 1] = v[x];
        }
    }
    if ((rc = av_hwframe_get_buffer(ctx->hw_frames_ctx, hw, 0)) < 0) goto end;
    if ((rc = av_hwframe_transfer_data(hw, nv12, 0)) < 0) goto end;
    av_frame_copy_props(hw, src); // pts, pict_type (a requested key frame)
    rc = avcodec_send_frame(ctx, hw);
end:
    av_frame_free(&nv12);
    av_frame_free(&hw);
    return rc;
}

// FFmpeg owns the primary-context reference shared by the GL interop and encoder.
int av_vesktop_cuda_device_create(const char* selector, AVBufferRef** output, void** context)
{
    AVDictionary* options = NULL;
    int rc = av_dict_set(&options, "primary_ctx", "1", 0);
    if (rc < 0) return rc;
    AVBufferRef* device = NULL;
    rc = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_CUDA, selector, options, 0);
    av_dict_free(&options);
    if (rc < 0) return rc;
    const AVHWDeviceContext* hw = (const AVHWDeviceContext*)device->data;
    const AVCUDADeviceContext* cuda = hw->hwctx;
    *context = cuda->cuda_ctx;
    *output = device;
    return 0;
}

// AVFrames keep the pool and hence the CUDA context alive.
int av_vesktop_cuda_pool_create(AVBufferRef* device, int width, int height, AVBufferRef** output)
{
    if (width <= 0 || height <= 0 || (width & 1) || (height & 1)) return AVERROR(EINVAL);
    AVBufferRef* frames = av_hwframe_ctx_alloc(device);
    if (!frames) return AVERROR(ENOMEM);
    AVHWFramesContext* hw = (AVHWFramesContext*)frames->data;
    hw->format = AV_PIX_FMT_CUDA;
    hw->sw_format = AV_PIX_FMT_NV12;
    hw->width = width;
    hw->height = height;
    int rc = av_hwframe_ctx_init(frames);
    if (rc < 0) {
        av_buffer_unref(&frames);
        return rc;
    }
    *output = frames;
    return 0;
}

int av_vesktop_cuda_encoder_attach(AVCodecContext* ctx, AVBufferRef* frames)
{
    const AVHWFramesContext* hw = (const AVHWFramesContext*)frames->data;
    if (hw->format != AV_PIX_FMT_CUDA || hw->sw_format != AV_PIX_FMT_NV12 ||
        hw->width != ctx->width || hw->height != ctx->height) return AVERROR(EINVAL);
    int rc = av_buffer_replace(&ctx->hw_frames_ctx, frames);
    if (rc < 0) return rc;
    ctx->pix_fmt = AV_PIX_FMT_CUDA;
    ctx->sw_pix_fmt = AV_PIX_FMT_NV12;
    return 0;
}

typedef struct CudaAtlas {
    AVBufferRef* device;
    void* library;
    CUgraphicsResource resource;
    tcuCtxPushCurrent_v2* push;
    tcuCtxPopCurrent_v2* pop;
    tcuGraphicsUnregisterResource* unregister;
    tcuGraphicsMapResources* map;
    tcuGraphicsUnmapResources* unmap;
    tcuGraphicsSubResourceGetMappedArray* array;
    tcuMemcpy2DAsync_v2* copy;
    tcuStreamSynchronize* synchronize;
} CudaAtlas;

static CUcontext atlas_context(const CudaAtlas* atlas)
{
    const AVHWDeviceContext* hw = (const AVHWDeviceContext*)atlas->device->data;
    const AVCUDADeviceContext* cuda = hw->hwctx;
    return cuda->cuda_ctx;
}

void av_vesktop_cuda_atlas_destroy(CudaAtlas** handle)
{
    CudaAtlas* atlas = *handle;
    if (!atlas) return;
    if (atlas->resource && atlas->push(atlas_context(atlas)) == CUDA_SUCCESS) {
        CUcontext previous;
        atlas->unregister(atlas->resource);
        atlas->pop(&previous);
    }
    av_buffer_unref(&atlas->device);
    if (atlas->library) dlclose(atlas->library);
    av_freep(handle);
}

// A GL_RGBA8 texture packs four adjacent NV12 bytes per texel. Luma rows
// precede the interleaved chroma rows. The caller owns GL and the texture.
int av_vesktop_cuda_atlas_register(AVBufferRef* device, unsigned texture, CudaAtlas** output)
{
    CudaAtlas* atlas = av_mallocz(sizeof(*atlas));
    if (!atlas) return AVERROR(ENOMEM);
    atlas->device = av_buffer_ref(device);
    atlas->library = dlopen("libcuda.so.1", RTLD_LOCAL | RTLD_NOW);
    int rc = AVERROR(ENOSYS);
    if (!atlas->device || !atlas->library) goto done;
#define LOAD(member, symbol) do { \
    atlas->member = dlsym(atlas->library, symbol); \
    if (!atlas->member) goto done; \
} while (0)
    LOAD(push, "cuCtxPushCurrent_v2");
    LOAD(pop, "cuCtxPopCurrent_v2");
    LOAD(unregister, "cuGraphicsUnregisterResource");
    LOAD(map, "cuGraphicsMapResources");
    LOAD(unmap, "cuGraphicsUnmapResources");
    LOAD(array, "cuGraphicsSubResourceGetMappedArray");
    LOAD(copy, "cuMemcpy2DAsync_v2");
    LOAD(synchronize, "cuStreamSynchronize");
#undef LOAD
    tcuGraphicsGLRegisterImage* registerImage = dlsym(atlas->library, "cuGraphicsGLRegisterImage");
    if (!registerImage) goto done;
    rc = AVERROR(EIO);
    if (atlas->push(atlas_context(atlas)) != CUDA_SUCCESS) goto done;
    // GL_TEXTURE_2D and CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY.
    CUresult result = registerImage(&atlas->resource, texture, 0x0de1, 1);
    CUcontext previous;
    atlas->pop(&previous);
    if (result == CUDA_SUCCESS) {
        *output = atlas;
        return 0;
    }
done:
    av_vesktop_cuda_atlas_destroy(&atlas);
    return rc;
}

int av_vesktop_cuda_atlas_copy(CudaAtlas* atlas, AVBufferRef* pool, AVFrame** output)
{
    const AVHWFramesContext* hw = (const AVHWFramesContext*)pool->data;
    if (hw->device_ref->data != atlas->device->data ||
        hw->format != AV_PIX_FMT_CUDA || hw->sw_format != AV_PIX_FMT_NV12) return AVERROR(EINVAL);

    AVFrame* frame = av_frame_alloc();
    if (!frame) return AVERROR(ENOMEM);
    int rc = av_hwframe_get_buffer(pool, frame, 0);
    if (rc < 0) goto done;
    rc = AVERROR(EIO);
    if (atlas->push(atlas_context(atlas)) != CUDA_SUCCESS) goto done;
    if (atlas->map(1, &atlas->resource, NULL) == CUDA_SUCCESS) {
        CUarray array;
        if (atlas->array(&array, atlas->resource, 0, 0) == CUDA_SUCCESS) {
            CUDA_MEMCPY2D copy = {0};
            copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
            copy.srcArray = array;
            copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.WidthInBytes = frame->width;
            for (int plane = 0; plane < 2; ++plane) {
                copy.srcY = plane ? frame->height : 0;
                copy.dstDevice = (CUdeviceptr)(uintptr_t)frame->data[plane];
                copy.dstPitch = frame->linesize[plane];
                copy.Height = plane ? frame->height / 2 : frame->height;
                if (atlas->copy(&copy, NULL) != CUDA_SUCCESS) break;
                if (plane == 1) rc = 0;
            }
        }
        if (atlas->unmap(1, &atlas->resource, NULL) != CUDA_SUCCESS) rc = AVERROR(EIO);
        // Finish the copy before the caller publishes the frame or reuses GL storage.
        if (atlas->synchronize(NULL) != CUDA_SUCCESS) rc = AVERROR(EIO);
    }
    CUcontext previous;
    if (atlas->pop(&previous) != CUDA_SUCCESS) rc = AVERROR(EIO);
done:
    if (rc < 0) av_frame_free(&frame);
    else *output = frame;
    return rc;
}

AVBufferRef* av_vesktop_cuda_frame_pool(const AVFrame* frame)
{
    return frame->hw_frames_ctx;
}

const void* av_vesktop_cuda_frame_pool_id(const AVFrame* frame)
{
    return frame->hw_frames_ctx->data;
}

int av_vesktop_cuda_send(AVCodecContext* ctx, const AVFrame* src, int64_t pts, int key)
{
    AVFrame* frame = av_frame_clone(src);
    if (!frame) return AVERROR(ENOMEM);
    frame->pts = pts;
    frame->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    int rc = avcodec_send_frame(ctx, frame);
    av_frame_free(&frame);
    return rc;
}

int av_vesktop_cuda_download_i420(const AVFrame* src, uint8_t* y, int yStride,
                                 uint8_t* u, int uStride, uint8_t* v, int vStride)
{
    AVFrame* cpu = av_frame_alloc();
    if (!cpu) return AVERROR(ENOMEM);
    int rc = av_hwframe_transfer_data(cpu, src, 0);
    if (rc >= 0 && cpu->format != AV_PIX_FMT_NV12) rc = AVERROR(EINVAL);
    if (rc >= 0) {
        for (int row = 0; row < cpu->height; row++)
            memcpy(y + row * yStride, cpu->data[0] + row * cpu->linesize[0], cpu->width);
        for (int row = 0; row < cpu->height / 2; row++) {
            const uint8_t* uv = cpu->data[1] + row * cpu->linesize[1];
            for (int x = 0; x < cpu->width / 2; x++) {
                u[row * uStride + x] = uv[2 * x];
                v[row * vStride + x] = uv[2 * x + 1];
            }
        }
    }
    av_frame_free(&cpu);
    return rc;
}

typedef struct CudaScaler {
    AVBufferRef* device;
    void* library;
    CUcontext context;
    CUmodule module;
    CUfunction kernel;
    tcuCtxPushCurrent_v2* push;
    tcuCtxPopCurrent_v2* pop;
    tcuModuleUnload* unload;
    tcuLaunchKernel* launch;
    tcuMemsetD8Async* fill;
    tcuStreamSynchronize* synchronize;
} CudaScaler;

void av_vesktop_cuda_scaler_destroy(CudaScaler** handle)
{
    CudaScaler* scaler = *handle;
    if (!scaler) return;
    if (scaler->module && scaler->push(scaler->context) == CUDA_SUCCESS) {
        CUcontext previous;
        scaler->unload(scaler->module);
        scaler->pop(&previous);
    }
    av_buffer_unref(&scaler->device);
    if (scaler->library) dlclose(scaler->library);
    av_freep(handle);
}

int av_vesktop_cuda_scaler_create(AVBufferRef* device, CudaScaler** output)
{
    CudaScaler* scaler = av_mallocz(sizeof(*scaler));
    if (!scaler) return AVERROR(ENOMEM);
    scaler->device = av_buffer_ref(device);
    scaler->library = dlopen("libcuda.so.1", RTLD_LOCAL | RTLD_NOW);
    int rc = AVERROR(ENOSYS);
    if (!scaler->device || !scaler->library) goto fail;
#define SCALE_LOAD(member, symbol) do { \
    scaler->member = dlsym(scaler->library, symbol); \
    if (!scaler->member) goto fail; \
} while (0)
    SCALE_LOAD(push, "cuCtxPushCurrent_v2");
    SCALE_LOAD(pop, "cuCtxPopCurrent_v2");
    SCALE_LOAD(unload, "cuModuleUnload");
    SCALE_LOAD(launch, "cuLaunchKernel");
    SCALE_LOAD(synchronize, "cuStreamSynchronize");
    scaler->fill = dlsym(scaler->library, "cuMemsetD8Async");
#undef SCALE_LOAD
    tcuModuleLoadData* load = dlsym(scaler->library, "cuModuleLoadData");
    tcuModuleGetFunction* function = dlsym(scaler->library, "cuModuleGetFunction");
    if (!load || !function) goto fail;
    scaler->context = ((const AVCUDADeviceContext*)((const AVHWDeviceContext*)device->data)->hwctx)->cuda_ctx;
    rc = AVERROR(EIO);
    if (scaler->push(scaler->context) != CUDA_SUCCESS) goto fail;
    CUresult result = load(&scaler->module, kNv12ScalePtx);
    if (!result) result = function(&scaler->kernel, scaler->module, "scale_plane");
    CUcontext previous;
    scaler->pop(&previous);
    if (result) goto fail;
    *output = scaler;
    return 0;
fail:
    av_vesktop_cuda_scaler_destroy(&scaler);
    return rc;
}

int av_vesktop_cuda_scale(CudaScaler* scaler, AVBufferRef* pool, const AVFrame* src,
                          int x, int y, int width, int height, AVFrame** output)
{
    if (x < 0 || y < 0 || width < 1 || height < 1 ||
        x > src->width - width || y > src->height - height ||
        src->format != AV_PIX_FMT_CUDA || !src->hw_frames_ctx) return AVERROR(EINVAL);
    const AVHWFramesContext* inputPool = (const AVHWFramesContext*)src->hw_frames_ctx->data;
    const AVHWFramesContext* outputPool = (const AVHWFramesContext*)pool->data;
    if (inputPool->sw_format != AV_PIX_FMT_NV12 || outputPool->format != AV_PIX_FMT_CUDA ||
        outputPool->sw_format != AV_PIX_FMT_NV12 || inputPool->device_ref->data != scaler->device->data ||
        outputPool->device_ref->data != scaler->device->data) return AVERROR(EINVAL);
    AVFrame* dst = av_frame_alloc();
    if (!dst) return AVERROR(ENOMEM);
    int rc = av_hwframe_get_buffer(pool, dst, 0);
    if (rc < 0) goto done;
    rc = AVERROR(EIO);
    if (scaler->push(scaler->context) != CUDA_SUCCESS) goto done;
    // Match WebRTC's I420 crop convention for chroma alignment: align the
    // origin down, and use ceil(crop size / 2) for the interleaved UV plane.
    x &= ~1;
    y &= ~1;
    CUresult result = CUDA_SUCCESS;
    for (int plane = 0; plane < 2 && !result; plane++) {
        CUdeviceptr input = (CUdeviceptr)(uintptr_t)src->data[plane];
        CUdeviceptr outputPtr = (CUdeviceptr)(uintptr_t)dst->data[plane];
        int outWidth = dst->width >> plane, outHeight = dst->height >> plane;
        int srcPitch = src->linesize[plane], dstPitch = dst->linesize[plane];
        int cropX = x >> plane, cropY = y >> plane;
        int cropW = (width + plane) >> plane, cropH = (height + plane) >> plane;
        int channels = plane ? 2 : 1;
        void* args[] = {&input, &outputPtr, &srcPitch, &dstPitch, &cropX, &cropY,
                        &cropW, &cropH, &outWidth, &outHeight, &channels};
        result = scaler->launch(scaler->kernel, (outWidth + 15) / 16, (outHeight + 15) / 16, 1,
                                16, 16, 1, 0, NULL, args, NULL);
    }
    CUresult sync = scaler->synchronize(NULL);
    CUcontext previous;
    if (scaler->pop(&previous) == CUDA_SUCCESS && !result && !sync) rc = 0;
done:
    if (rc < 0) av_frame_free(&dst);
    else *output = dst;
    return rc;
}

// Synthetic source for the native-frame simulcast test. Populate the
// hardware frame on the GPU so the fixture itself does not upload CPU pixels.
int av_vesktop_cuda_test_frame(CudaScaler* scaler, AVBufferRef* pool, unsigned luma, AVFrame** output)
{
    if (!scaler->fill) return AVERROR(ENOSYS);
    AVFrame* frame = av_frame_alloc();
    if (!frame) return AVERROR(ENOMEM);
    int rc = av_hwframe_get_buffer(pool, frame, 0);
    if (rc < 0) goto done;
    rc = AVERROR(EIO);
    if (scaler->push(scaler->context) != CUDA_SUCCESS) goto done;
    CUresult y = scaler->fill((CUdeviceptr)(uintptr_t)frame->data[0], luma,
                              (size_t)frame->linesize[0] * frame->height, NULL);
    CUresult uv = scaler->fill((CUdeviceptr)(uintptr_t)frame->data[1], 128,
                               (size_t)frame->linesize[1] * (frame->height / 2), NULL);
    CUresult sync = scaler->synchronize(NULL);
    CUcontext previous;
    if (scaler->pop(&previous) == CUDA_SUCCESS && !y && !uv && !sync) rc = 0;
done:
    if (rc < 0) av_frame_free(&frame);
    else *output = frame;
    return rc;
}

// Give FFmpeg reference-counted, read-only views of the caller's planes.
// Each buffer holds one reference so FFmpeg can retain the frame independently.
int av_vesktop_pin_i420(AVFrame* frame, void* owner, void (*retain)(void*), void (*release)(void*, uint8_t*))
{
    for (int i = 0; i < 3; i++) {
        const int shift = i != 0;
        const int rows = frame->height >> shift;
        const int cols = frame->width >> shift;
        if (rows <= 0 || cols <= 0 || !frame->data[i] || frame->linesize[i] < cols)
            return AVERROR(EINVAL);
    }
    for (int i = 0; i < 3; i++) {
        const int shift = i != 0;
        const size_t size = (size_t)frame->linesize[i] * ((frame->height >> shift) - 1) + (frame->width >> shift);
        retain(owner);
        frame->buf[i] = av_buffer_create(frame->data[i], size, release, owner, AV_BUFFER_FLAG_READONLY);
        if (!frame->buf[i]) {
            release(owner, NULL);
            for (int j = 0; j < i; j++) av_buffer_unref(&frame->buf[j]);
            return AVERROR(ENOMEM);
        }
    }
    return 0;
}
