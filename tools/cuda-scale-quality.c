// Verify the CUDA NV12 2x downscale against a box-filtered reference.
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <stdio.h>

typedef struct CudaScaler CudaScaler;
int av_vesktop_cuda_device_create(const char*, AVBufferRef**, void**);
int av_vesktop_cuda_pool_create(AVBufferRef*, int, int, AVBufferRef**);
int av_vesktop_cuda_scaler_create(AVBufferRef*, CudaScaler**);
void av_vesktop_cuda_scaler_destroy(CudaScaler**);
int av_vesktop_cuda_scale(CudaScaler*, AVBufferRef*, const AVFrame*, int, int, int, int, AVFrame**);

enum { WIDTH = 128, HEIGHT = 72 };

static int pattern(int plane, int channel, int x, int y, int phase)
{
    if (!plane) return ((x + phase) % 3 == 0 || (y + phase) % 7 == 0) ? 20 : 235;
    return channel ? 220 - (x * 3 + y * 7 + phase) % 112 : 16 + (x + y * 5 + phase) % 96;
}

int main(void)
{
    AVBufferRef *device = NULL, *source_pool = NULL, *target_pool = NULL;
    CudaScaler *scaler = NULL;
    void *context = NULL;
    AVFrame *cpu = av_frame_alloc(), *gpu = av_frame_alloc(), *output = av_frame_alloc(), *scaled = NULL;
    int result = 1;
    if (!cpu || !gpu || !output ||
        av_vesktop_cuda_device_create(NULL, &device, &context) < 0 ||
        av_vesktop_cuda_pool_create(device, WIDTH, HEIGHT, &source_pool) < 0 ||
        av_vesktop_cuda_pool_create(device, WIDTH / 2, HEIGHT / 2, &target_pool) < 0 ||
        av_vesktop_cuda_scaler_create(device, &scaler) < 0 ||
        av_hwframe_get_buffer(source_pool, gpu, 0) < 0) goto done;

    cpu->format = AV_PIX_FMT_NV12;
    cpu->width = WIDTH;
    cpu->height = HEIGHT;
    if (av_frame_get_buffer(cpu, 0) < 0) goto done;

    for (int phase = 0; phase < 4; ++phase) {
        for (int plane = 0; plane < 2; ++plane) {
            const int channels = plane + 1;
            for (int y = 0; y < HEIGHT / channels; ++y)
                for (int x = 0; x < WIDTH; ++x)
                    cpu->data[plane][y * cpu->linesize[plane] + x] =
                        pattern(plane, x % channels, x / channels, y, phase);
        }

        if (av_hwframe_transfer_data(gpu, cpu, 0) < 0 ||
            av_vesktop_cuda_scale(scaler, target_pool, gpu, 0, 0, WIDTH, HEIGHT, &scaled) < 0) goto done;
        if (phase == 3) {
            // The output still needs to be readable after the capture-side owners release it.
            av_frame_free(&gpu);
            av_vesktop_cuda_scaler_destroy(&scaler);
            av_buffer_unref(&source_pool);
            av_buffer_unref(&target_pool);
            av_buffer_unref(&device);
        }
        if (av_hwframe_transfer_data(output, scaled, 0) < 0) goto done;

        for (int plane = 0; plane < 2; ++plane) {
            const int channels = plane + 1;
            for (int y = 0; y < HEIGHT / 2 / channels; ++y) {
                for (int x = 0; x < WIDTH / 2; ++x) {
                    const int channel = x % channels;
                    const int sx = 2 * (x / channels);
                    const int sy = 2 * y;
                    const int average = (
                        pattern(plane, channel, sx, sy, phase) + pattern(plane, channel, sx + 1, sy, phase) +
                        pattern(plane, channel, sx, sy + 1, phase) + pattern(plane, channel, sx + 1, sy + 1, phase) + 2) / 4;
                    if (output->data[plane][y * output->linesize[plane] + x] != average) {
                        fprintf(stderr, "CUDA box filter mismatch at plane %d, byte %d, row %d, phase %d\n", plane, x, y, phase);
                        goto done;
                    }
                }
            }
        }
        av_frame_free(&scaled);
        av_frame_unref(output);
    }
    puts("CUDA NV12 box filter and retained output verified");
    result = 0;

done:
    av_frame_free(&scaled);
    av_frame_free(&output);
    av_frame_free(&gpu);
    av_frame_free(&cpu);
    if (scaler) av_vesktop_cuda_scaler_destroy(&scaler);
    av_buffer_unref(&target_pool);
    av_buffer_unref(&source_pool);
    av_buffer_unref(&device);
    return result;
}
