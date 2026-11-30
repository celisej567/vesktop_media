#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <stdio.h>
int main(void) {
    const AVCodec *codec = avcodec_find_encoder_by_name("libx264");
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    ctx->width = 128; ctx->height = 96;
    ctx->time_base = (AVRational){1, 30};
    ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    ctx->bit_rate = ctx->rc_max_rate = 2437000;
    ctx->rc_buffer_size = 1218500;
    av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
    if (avcodec_open2(ctx, codec, NULL) < 0) return 1;
    AVFrame *frame = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    frame->width = ctx->width; frame->height = ctx->height; frame->format = ctx->pix_fmt;
    if (av_frame_get_buffer(frame, 32) < 0) return 2;
    for (int i = 0; i < 3; ++i) {
        if (i == 1) {
            ctx->bit_rate = ctx->rc_max_rate = 521000;
            ctx->rc_buffer_size = 260500;
        }
        frame->pts = i;
        if (avcodec_send_frame(ctx, frame) < 0 || avcodec_receive_packet(ctx, packet) < 0) return 3;
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
}
