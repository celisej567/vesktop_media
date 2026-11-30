// Compiled against the bundled FFmpeg's headers so the addon does not access
// AVCodecContext or AVHWFramesContext through a guessed ABI.
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#ifdef __linux__
#include <libavutil/hwcontext_vaapi.h>
#include <va/va_drmcommon.h>
#include <unistd.h>
#endif

#ifdef _WIN32
#define VV_EXPORT __declspec(dllexport)
#else
#define VV_EXPORT
#endif

VV_EXPORT unsigned av_vesktop_hw_decode_version(void)
{
    return LIBAVCODEC_VERSION_INT;
}

VV_EXPORT int64_t av_vesktop_decode_frame_pts(const AVFrame* frame)
{
    return frame->pts;
}

VV_EXPORT int av_vesktop_hw_decode_profile(const AVCodecContext* ctx)
{
    return ctx->profile;
}

// Select only the initialized device's format. A profile that cannot use it
// triggers a fresh software decoder at a keyframe.
static enum AVPixelFormat decode_format(AVCodecContext* ctx, const enum AVPixelFormat* formats)
{
    for (; *formats != AV_PIX_FMT_NONE; formats++) {
        const AVCodecHWConfig* config;
        for (int i = 0; (config = avcodec_get_hw_config(ctx->codec, i)); i++) {
            AVHWDeviceContext* device = (AVHWDeviceContext*)ctx->hw_device_ctx->data;
            if (config->pix_fmt == *formats && config->device_type == device->type &&
                (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) return *formats;
        }
    }
    return AV_PIX_FMT_NONE;
}

VV_EXPORT int av_vesktop_hw_decode_supports(const AVCodec* codec, const char* type)
{
    enum AVHWDeviceType hw_type = av_hwdevice_find_type_by_name(type);
    if (hw_type == AV_HWDEVICE_TYPE_NONE) return 0;
    for (int i = 0;; i++) {
        const AVCodecHWConfig* config = avcodec_get_hw_config(codec, i);
        if (!config) return 0;
        if (config->device_type == hw_type && (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) return 1;
    }
}

VV_EXPORT int av_vesktop_hw_decode_create_device(const char* type, const char* device, AVBufferRef** output)
{
    return av_hwdevice_ctx_create(output, av_hwdevice_find_type_by_name(type), device, NULL, 0);
}

VV_EXPORT int av_vesktop_hw_decode_attach_device(AVCodecContext* ctx, AVBufferRef* device)
{
    ctx->hw_device_ctx = av_buffer_ref(device);
    if (!ctx->hw_device_ctx) return AVERROR(ENOMEM);
    ctx->get_format = decode_format;
    return 0;
}

VV_EXPORT int av_vesktop_hw_decode_open(AVCodecContext* ctx, const AVCodec* codec, const char* type, const char* device)
{
    if (!av_vesktop_hw_decode_supports(codec, type)) return AVERROR(ENOSYS);
    int rc = av_vesktop_hw_decode_create_device(type, device, &ctx->hw_device_ctx);
    if (rc < 0) return rc;
    ctx->get_format = decode_format;
    return 0;
}

#ifdef __linux__
static int probe_drm_prime(const AVFrame* surface, uint32_t* fourcc, uint64_t* modifier, int* planes)
{
    if (surface->format != AV_PIX_FMT_VAAPI || !surface->hw_frames_ctx) return AVERROR(ENOSYS);
    const AVHWFramesContext* frames = (const AVHWFramesContext*)surface->hw_frames_ctx->data;
    const AVVAAPIDeviceContext* device = frames->device_ctx->hwctx;
    VADRMPRIMESurfaceDescriptor desc = {0};
    VAStatus status = vaExportSurfaceHandle(device->display, (VASurfaceID)(uintptr_t)surface->data[3],
                                           VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                           VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &desc);
    if (status != VA_STATUS_SUCCESS) return AVERROR(ENOSYS);

    int rc = 0;
    if (desc.num_layers < 1 || desc.num_layers > 4 || desc.num_objects < 1 || desc.num_objects > 4) {
        rc = AVERROR_INVALIDDATA;
    } else {
        *fourcc = desc.layers[0].drm_format;
        *modifier = desc.objects[0].drm_format_modifier;
        *planes = 0;
        for (uint32_t layer = 0; layer < desc.num_layers; layer++) {
            uint32_t count = desc.layers[layer].num_planes;
            if (count < 1 || count > 4) {
                rc = AVERROR_INVALIDDATA;
                break;
            }
            *planes += count;
            for (uint32_t plane = 0; plane < count; plane++) {
                uint32_t object = desc.layers[layer].object_index[plane];
                if (object >= desc.num_objects || desc.objects[object].fd < 0 ||
                    desc.layers[layer].offset[plane] >= desc.objects[object].size || !desc.layers[layer].pitch[plane])
                    rc = AVERROR_INVALIDDATA;
            }
        }
    }
    // A probe inspects descriptor metadata only. The frame's existing
    // transfer handles synchronization and consumes pixels as before.
    for (uint32_t object = 0; object < desc.num_objects && object < 4; object++) {
        int fd = desc.objects[object].fd;
        if (fd < 0) continue;
        for (uint32_t previous = 0; previous < object; previous++)
            if (desc.objects[previous].fd == fd) fd = -1;
        if (fd >= 0) close(fd);
    }
    return rc;
}
#endif

VV_EXPORT int av_vesktop_hw_decode_download(AVFrame* output, AVFrame* surface)
{
    int rc = av_hwframe_transfer_data(output, surface, 0);
    if (rc >= 0) output->pts = surface->pts;
    av_frame_unref(surface);
    return rc;
}

VV_EXPORT int av_vesktop_hw_decode_receive(AVCodecContext* ctx, AVFrame* output, AVFrame* surface)
{
    int rc = avcodec_receive_frame(ctx, surface);
    return rc < 0 ? rc : av_vesktop_hw_decode_download(output, surface);
}

#ifdef __linux__
VV_EXPORT int av_vesktop_hw_decode_receive_drm(AVCodecContext* ctx, AVFrame* output, AVFrame* surface,
                                               int* status, uint32_t* fourcc, uint64_t* modifier, int* planes)
{
    int rc = avcodec_receive_frame(ctx, surface);
    if (rc < 0) return rc;
    *status = probe_drm_prime(surface, fourcc, modifier, planes);
    return av_vesktop_hw_decode_download(output, surface);
}
#endif
