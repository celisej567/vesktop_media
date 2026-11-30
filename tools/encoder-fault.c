// This symbol replaces avcodec_send_frame in the test-only FFmpeg library.
#include <libavcodec/avcodec.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

extern int vesktop_real_send(AVCodecContext*, const AVFrame*);

int avcodec_send_frame(AVCodecContext* ctx, const AVFrame* frame)
{
    static atomic_int nvenc_frames;
    if (frame && ctx->codec) {
        const char* width = getenv("VESKTOP_MEDIA_TEST_ENCODER_FAULT_WIDTH");
        if ((!strcmp(ctx->codec->name, "h264_nvenc") || !strcmp(ctx->codec->name, "hevc_nvenc")) &&
            (!width || ctx->width == atoi(width))) {
            const int index = ++nvenc_frames;
            if (index >= 16 && getenv("VESKTOP_MEDIA_TEST_ENCODER_STALL")) return AVERROR(EAGAIN);
            if (index == 16) return AVERROR(getenv("VESKTOP_MEDIA_TEST_ENCODER_EAGAIN") ? EAGAIN : EIO);
            if (index == 17 && getenv("VESKTOP_MEDIA_TEST_ENCODER_FAULT_HYBRID")) return AVERROR(EIO);
        }
        if (getenv("VESKTOP_MEDIA_TEST_ENCODER_EXHAUST") &&
            (!strcmp(ctx->codec->name, "libx264") || !strcmp(ctx->codec->name, "libx265")))
            return AVERROR(EIO);
    }
    return vesktop_real_send(ctx, frame);
}
