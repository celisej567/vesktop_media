// Test-only replacement for one failed readback while the hardware session is active.
#include <libavcodec/avcodec.h>
#include <stdatomic.h>

extern int vesktop_real_hw_receive(AVCodecContext*, AVFrame*, AVFrame*);

int av_vesktop_hw_decode_receive(AVCodecContext* ctx, AVFrame* output, AVFrame* surface)
{
    static atomic_int completed;
    int rc = vesktop_real_hw_receive(ctx, output, surface);
    if (rc == 0 && ++completed == 16) {
        av_frame_unref(output);
        return AVERROR(EIO);
    }
    return rc;
}
