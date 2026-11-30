#include <EGL/egl.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <time.h>
#include <EGL/eglext.h>
#include <cudaEGL.h>
#include <cudaGL.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <fcntl.h>
#include <gbm.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define CUDA(call) do { CUresult rc = (call); if (rc) { const char *name = NULL; cuGetErrorName(rc, &name); fprintf(stderr, "%s: %s (%d)\n", #call, name ? name : "?", rc); return 1; } } while (0)
static GLuint shader(GLenum kind, const char *source) {
    GLuint id = glCreateShader(kind);
    glShaderSource(id, 1, &source, NULL);
    glCompileShader(id);
    GLint ok;
    glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
    if (ok) return id;
    char message[1024];
    glGetShaderInfoLog(id, sizeof(message), NULL, message);
    fprintf(stderr, "%s\n", message);
    return 0;
}

// Read back only the decoded test bitstream, never the raw encoder input.
static int verify_packets(AVCodecContext *decoder, AVPacket *packet, AVFrame *decoded, int width, int height, unsigned *checked)
{
    if (avcodec_send_packet(decoder, packet) < 0) return -1;
    int rc;
    while ((rc = avcodec_receive_frame(decoder, decoded)) == 0) {
        if (decoded->format != AV_PIX_FMT_YUV420P || decoded->width != width || decoded->height != height) return -1;
        const int positions[][2] = {{0, 0}, {width / 2, height / 2}, {width - 1, height - 1}};
        for (unsigned i = 0; i < sizeof(positions) / sizeof(*positions); ++i) {
            int x = positions[i][0], y = positions[i][1];
            int luma = decoded->data[0][y * decoded->linesize[0] + x];
            int u = decoded->data[1][y / 2 * decoded->linesize[1] + x / 2];
            int v = decoded->data[2][y / 2 * decoded->linesize[2] + x / 2];
            if (luma < 59 || luma > 67 || u < 98 || u > 107 || v < 235 || v > 244) {
                fprintf(stderr, "Unexpected red at %d,%d: Y=%d U=%d V=%d\n", x, y, luma, u, v);
                return -1;
            }
        }
        ++*checked;
        av_frame_unref(decoded);
    }
    return rc == AVERROR(EAGAIN) || rc == AVERROR_EOF ? 0 : -1;
}

extern int av_vesktop_cuda_device_create(const char *selector, AVBufferRef **output, void **context);
extern int av_vesktop_cuda_pool_create(AVBufferRef *device, int width, int height, AVBufferRef **output);
extern int av_vesktop_cuda_encoder_attach(AVCodecContext *ctx, AVBufferRef *frames);
extern int av_vesktop_cuda_send(AVCodecContext *ctx, const AVFrame *frame, int64_t pts, int key);
extern int av_vesktop_cuda_download_i420(const AVFrame *src, uint8_t *y, int yStride,
                                         uint8_t *u, int uStride, uint8_t *v, int vStride);

typedef struct CudaScaler CudaScaler;
extern int av_vesktop_cuda_scaler_create(AVBufferRef *device, CudaScaler **output);
extern void av_vesktop_cuda_scaler_destroy(CudaScaler **scaler);
extern int av_vesktop_cuda_scale(CudaScaler *scaler, AVBufferRef *pool, const AVFrame *src,
                                 int x, int y, int width, int height, AVFrame **output);
typedef struct CudaAtlas CudaAtlas;
extern int av_vesktop_cuda_atlas_register(AVBufferRef *device, unsigned texture, CudaAtlas **output);
extern int av_vesktop_cuda_atlas_copy(CudaAtlas *atlas, AVBufferRef *pool, AVFrame **output);
extern void av_vesktop_cuda_atlas_destroy(CudaAtlas **atlas);

static uint64_t now_ns(clockid_t clock)
{
    struct timespec now;
    clock_gettime(clock, &now);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int encode(CUgraphicsResource resource, AVBufferRef *device, const char *encoder, int fps, int width, int height, GLuint atlasTexture)
{
    const int benchmark = getenv("VV_TEST_CUDA_BENCH") != NULL;
    const int hybrid = getenv("VV_TEST_CUDA_BENCH_HYBRID") != NULL;
    const int oddCrop = getenv("VV_TEST_CUDA_ODD_CROP") != NULL;
    if (hybrid && !atlasTexture) return 5;
    CUmodule module = NULL;
    CUfunction kernel = NULL;
    CudaAtlas *atlas = NULL;
    CudaScaler *scaler = NULL;
    AVBufferRef *inputPool = NULL;
    if (atlasTexture) {
        glBindTexture(GL_TEXTURE_2D, atlasTexture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1920 / 4, 1080 * 3 / 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glViewport(0, 0, 1920 / 4, 1080 * 3 / 2);
        GLint program;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glUniform2f(glGetUniformLocation(program, "size"), 1920, 1080);
        if (av_vesktop_cuda_atlas_register(device, atlasTexture, &atlas) < 0 ||
            av_vesktop_cuda_pool_create(device, 1920, 1080, &inputPool) < 0 ||
            av_vesktop_cuda_scaler_create(device, &scaler) < 0) {
            fprintf(stderr, "Cannot initialize CUDA atlas, pool or scaler\n");
            return 5;
        }
    } else {
        CUDA(cuModuleLoad(&module, "rgb-to-nv12.cubin"));
        CUDA(cuModuleGetFunction(&kernel, module, "convert"));
    }
    AVBufferRef *frames = NULL;
    int rc = av_vesktop_cuda_pool_create(device, width, height, &frames);
    if (rc < 0) { fprintf(stderr, "CUDA frame pool %d\n", rc); return 5; }
    AVDictionary *options = NULL;
    const AVCodec *codec = avcodec_find_encoder_by_name(encoder);
    if (!codec) return 5;
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    if (!ctx) return 5;
    ctx->width = width; ctx->height = height;
    if (hybrid) ctx->pix_fmt = AV_PIX_FMT_NV12;
    else if (av_vesktop_cuda_encoder_attach(ctx, frames) < 0) return 5;
    AVBufferRef *outputPool = av_buffer_ref(frames);
    if (!outputPool) return 5;
    av_buffer_unref(&frames);
    ctx->time_base = (AVRational){1, fps};
    ctx->framerate = (AVRational){fps, 1};
    ctx->bit_rate = 3000000;
    av_dict_set(&options, "tune", "ll", 0);
    av_dict_set(&options, "zerolatency", "1", 0);
    rc = avcodec_open2(ctx, codec, &options);
    av_dict_free(&options);
    if (rc < 0) { fprintf(stderr, "encoder open %d\n", rc); return 5; }
    AVPacket *packet = av_packet_alloc();
    const AVCodec *decoderCodec = avcodec_find_decoder(codec->id);
    AVCodecContext *decoder = avcodec_alloc_context3(decoderCodec);
    AVFrame *decoded = av_frame_alloc();
    if (!packet || !decoderCodec || !decoder || !decoded || avcodec_open2(decoder, decoderCodec, NULL) < 0) return 5;
    unsigned checked = 0, packets = 0;
    size_t bytes = 0;
    float scaleX = 1920.f / width, scaleY = 1080.f / height;
    int frameCount = 120;
    const char *count = benchmark ? getenv("VV_TEST_CUDA_BENCH_FRAMES") : NULL;
    if (count) {
        char *end = NULL;
        long parsed = strtol(count, &end, 10);
        if (*end || parsed < 120 || parsed > 3600) return 5;
        frameCount = parsed;
    }
    uint64_t elapsed = 0, cpuElapsed = 0;
    uint64_t processStart = 0, processWallStart = 0;
    GLint motion = -1;
    if (benchmark && atlasTexture) {
        GLint program;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        motion = glGetUniformLocation(program, "motion");
    }
    const uint64_t epoch = now_ns(CLOCK_MONOTONIC);
    for (int i = 0; i < frameCount; ++i) {
        if (benchmark) {
            uint64_t deadline = epoch + (uint64_t)i * 1000000000 / fps;
            struct timespec at = {deadline / 1000000000, deadline % 1000000000};
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, NULL) == EINTR) {}
        }
        const uint64_t start = now_ns(CLOCK_MONOTONIC);
        const uint64_t cpuStart = now_ns(CLOCK_THREAD_CPUTIME_ID);
        if (i == 15) {
            processStart = now_ns(CLOCK_PROCESS_CPUTIME_ID);
            processWallStart = start;
        }
        if (motion >= 0) glUniform1f(motion, 100 + (i % 120) * 3);
        // Keep CUDA's mapping strictly between the GL draw and reuse of the texture.
        glDrawArrays(GL_TRIANGLES, 0, 3);
        if (glGetError() != GL_NO_ERROR) return 5;
        AVFrame *frame = NULL;
        if (atlas) {
            AVFrame *source = NULL;
            if (av_vesktop_cuda_atlas_copy(atlas, inputPool, &source) < 0) return 5;
            int scaling = av_vesktop_cuda_scale(scaler, outputPool, source, 16 + oddCrop, 18 + oddCrop,
                                                  1888 - oddCrop, 1044 - oddCrop, &frame);
            av_frame_free(&source);
            if (scaling < 0) {
                fprintf(stderr, "CUDA scaling: %d\n", scaling);
                return 5;
            }
        } else {
            CUDA(cuGraphicsMapResources(1, &resource, 0));
            CUarray image;
            CUDA(cuGraphicsSubResourceGetMappedArray(&image, resource, 0, 0));
            const CUDA_RESOURCE_DESC resourceDesc = { .resType = CU_RESOURCE_TYPE_ARRAY, .res.array.hArray = image };
            const CUDA_TEXTURE_DESC textureDesc = { .flags = CU_TRSF_READ_AS_INTEGER };
            CUtexObject input;
            CUDA(cuTexObjectCreate(&input, &resourceDesc, &textureDesc, NULL));
            frame = av_frame_alloc();
            if (!frame || av_hwframe_get_buffer(ctx->hw_frames_ctx, frame, 0) < 0) return 5;
            frame->pts = i;
            void *args[] = {&input, &frame->data[0], &frame->data[1], &frame->linesize[0], &frame->linesize[1],
                            &width, &height, &scaleX, &scaleY};
            CUDA(cuLaunchKernel(kernel, (width + 31) / 32, (height + 15) / 16, 1, 16, 8, 1, 0, 0, args, NULL));
            CUDA(cuCtxSynchronize());
            CUDA(cuTexObjectDestroy(input));
            CUDA(cuGraphicsUnmapResources(1, &resource, 0));
        }
        if (i == 0 && getenv("VV_TEST_CUDA_READBACK")) {
            size_t pixels = (size_t)width * height;
            uint8_t *cpu = calloc(pixels * 3 / 2, 1);
            if (!cpu) return 5;
            uint8_t *uPlane = cpu + pixels;
            uint8_t *vPlane = uPlane + pixels / 4;
            int readback = av_vesktop_cuda_download_i420(frame, cpu, width, uPlane, width / 2, vPlane, width / 2);
            int y = cpu[height / 2 * width + width / 2];
            int u = uPlane[height / 4 * (width / 2) + width / 4];
            int v = vPlane[height / 4 * (width / 2) + width / 4];
            free(cpu);
            if (readback < 0 || y != 63 || u != 102 || v != 240) return 5;
            puts("Explicit CPU fallback readback: red I420");
        }
        if (hybrid) {
            AVFrame *cpu = av_frame_alloc();
            if (!cpu || av_hwframe_transfer_data(cpu, frame, 0) < 0 || cpu->format != AV_PIX_FMT_NV12) return 5;
            cpu->pts = i;
            cpu->pict_type = i ? AV_PICTURE_TYPE_NONE : AV_PICTURE_TYPE_I;
            rc = avcodec_send_frame(ctx, cpu);
            av_frame_free(&cpu);
        } else {
            rc = av_vesktop_cuda_send(ctx, frame, i, i == 0);
        }
        if (i >= 15) {
            cpuElapsed += now_ns(CLOCK_THREAD_CPUTIME_ID) - cpuStart;
            elapsed += now_ns(CLOCK_MONOTONIC) - start;
        }
        av_frame_free(&frame);
        if (rc < 0) { fprintf(stderr, "send: %d\n", rc); return 5; }
        while (avcodec_receive_packet(ctx, packet) == 0) {
            ++packets;
            bytes += packet->size;
            if (verify_packets(decoder, packet, decoded, width, height, &checked) < 0) return 5;
            av_packet_unref(packet);
        }
    }
    const uint64_t processElapsed = now_ns(CLOCK_PROCESS_CPUTIME_ID) - processStart;
    const uint64_t wallElapsed = now_ns(CLOCK_MONOTONIC) - processWallStart;
    if (avcodec_send_frame(ctx, NULL) < 0) return 5;
    while (avcodec_receive_packet(ctx, packet) == 0) {
        ++packets;
        bytes += packet->size;
        if (verify_packets(decoder, packet, decoded, width, height, &checked) < 0) return 5;
        av_packet_unref(packet);
    }
    if (verify_packets(decoder, NULL, decoded, width, height, &checked) < 0) return 5;
    printf("Decoded red frames: %u\n", checked);
    if (benchmark)
        printf("A/B %s %s %dx%d@%d: samples=%d meanUs=%.1f threadCpuUs=%.1f processCpuPercent=%.1f\n",
               encoder, hybrid ? "host-roundtrip" : "cuda", width, height, fps, frameCount - 15,
               elapsed / (1000.0 * (frameCount - 15)), cpuElapsed / (1000.0 * (frameCount - 15)),
               100.0 * processElapsed / wallElapsed);
    av_frame_free(&decoded);
    avcodec_free_context(&decoder);
    printf("%s CUDA NV12 %dx%d@%d: %u packets, %zu bytes\n", encoder, width, height, fps, packets, bytes);
    av_packet_free(&packet);
    avcodec_free_context(&ctx);
    av_vesktop_cuda_atlas_destroy(&atlas);
    av_vesktop_cuda_scaler_destroy(&scaler);
    av_buffer_unref(&inputPool);
    av_buffer_unref(&outputPool);
    if (module) CUDA(cuModuleUnload(module));
    return packets == (unsigned)frameCount && checked == packets && bytes ? 0 : 5;
}

int main(int argc, char **argv) {
    int drm = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (drm < 0) { perror("DRM"); return 2; }
    struct gbm_device *gbm = gbm_create_device(drm);
    if (!gbm) { perror("GBM"); return 2; }
    uint64_t modifier = UINT64_C(0x300000000e08014);
    struct gbm_bo *bo = gbm_bo_create_with_modifiers(gbm, 1920, 1080, GBM_FORMAT_XRGB8888, &modifier, 1);
    if (!bo) { perror("GBM modifier"); return 2; }
    int fd = gbm_bo_get_fd(bo);
    modifier = gbm_bo_get_modifier(bo);
    fprintf(stderr, "GBM modifier=%" PRIx64 " planes=%d pitch=%u\n", modifier, gbm_bo_get_plane_count(bo), gbm_bo_get_stride(bo));
    if (fd < 0 || gbm_bo_get_plane_count(bo) != 1) return 2;
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    if (!eglInitialize(display, NULL, NULL)) { fprintf(stderr, "eglInitialize: 0x%x\n", eglGetError()); return 2; }
    const EGLAttrib attributes[] = {
        EGL_WIDTH, 1920, EGL_HEIGHT, 1080, EGL_LINUX_DRM_FOURCC_EXT, GBM_FORMAT_XRGB8888,
        EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, gbm_bo_get_offset(bo, 0),
        EGL_DMA_BUF_PLANE0_PITCH_EXT, gbm_bo_get_stride(bo),
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (uint32_t)modifier,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, modifier >> 32, EGL_NONE
    };
    EGLImage image = eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attributes);
    if (image == EGL_NO_IMAGE) { fprintf(stderr, "eglCreateImage: 0x%x\n", eglGetError()); return 2; }
    fprintf(stderr, "EGL DMA-BUF import OK\n");
    AVBufferRef *device = NULL;
    void *rawContext = NULL;
    if (av_vesktop_cuda_device_create("0", &device, &rawContext) < 0) return 5;
    CUcontext context = rawContext;
    CUgraphicsResource resource = NULL;
    CUDA(cuCtxPushCurrent(context));
    if (argc > 1) {
        const EGLint confAttrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
        const EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        const EGLint surfaceAttrs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
        EGLConfig config;
        EGLint count;
        if (!eglBindAPI(EGL_OPENGL_ES_API) || !eglChooseConfig(display, confAttrs, &config, 1, &count) || !count) return 3;
        EGLContext glContext = eglCreateContext(display, config, EGL_NO_CONTEXT, ctxAttrs);
        EGLSurface pbuffer = eglCreatePbufferSurface(display, config, surfaceAttrs);
        if (!eglMakeCurrent(display, pbuffer, pbuffer, glContext)) return 3;
        const int useAtlas = argc > 5;
        GLuint texture;
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1920, 1080, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        if (argc > 2) {
            GLuint fbo;
            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return 4;
            GLuint input;
            glGenTextures(1, &input);
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, input);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind_image =
                (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
            if (!bind_image) return 4;
            // Fill the exported surface on the GPU before importing it as an input texture.
            GLuint fixture, fixtureFbo;
            glGenTextures(1, &fixture);
            glBindTexture(GL_TEXTURE_2D, fixture);
            bind_image(GL_TEXTURE_2D, image);
            glGenFramebuffers(1, &fixtureFbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fixtureFbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fixture, 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                fprintf(stderr, "DMA-BUF fixture is not renderable\n");
                return 4;
            }
            if (useAtlas) {
                glClearColor(0, 0, 1, 1);
                glClear(GL_COLOR_BUFFER_BIT);
                glEnable(GL_SCISSOR_TEST);
                glScissor(16, 18, 1888, 1044);
            }
            glClearColor(1, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glDisable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            bind_image(GL_TEXTURE_EXTERNAL_OES, image);
            GLuint vs = shader(GL_VERTEX_SHADER,
                "#version 300 es\nout vec2 uv; void main(){uv=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
                "gl_Position=vec4(uv*2.-1.,0.,1.);}");
            const char *atlasShader =
                "#version 300 es\n#extension GL_OES_EGL_image_external_essl3 : require\n"
                "precision highp float; uniform samplerExternalOES src; uniform vec2 size; uniform float motion; out vec4 color;"
                "vec3 rgb(vec2 p){if(motion>0.&&p.x>=motion&&p.x<motion+120.&&p.y>=180.&&p.y<280.)return vec3(0,255,0);"
                "return texture(src,(p+vec2(.5))/size).rgb*255.;}"
                "float y(vec2 p){return dot(rgb(p),vec3(.182586,.614231,.062007))+16.;}"
                "vec2 uv(vec2 p){vec3 c=(rgb(p)+rgb(p+vec2(1,0))+rgb(p+vec2(0,1))+rgb(p+1.))*.25;"
                "return vec2(dot(c,vec3(-.100644,-.338572,.439216)),dot(c,vec3(.439216,-.398942,-.040274)))+128.;}"
                "void main(){vec2 p=floor(gl_FragCoord.xy); p.x*=4.;"
                "color=(p.y<size.y?vec4(y(p),y(p+vec2(1,0)),y(p+vec2(2,0)),y(p+vec2(3,0))):"
                "vec4(uv(vec2(p.x,2.*(p.y-size.y))),uv(vec2(p.x+2.,2.*(p.y-size.y)))))/255.;}";
            GLuint fs = shader(GL_FRAGMENT_SHADER, useAtlas ? atlasShader :
                "#version 300 es\n#extension GL_OES_EGL_image_external_essl3 : require\n"
                "precision highp float; in vec2 uv; uniform samplerExternalOES src; out vec4 color;"
                "void main(){color=texture(src,uv);}");
            if (!vs || !fs) return 4;
            GLuint program = glCreateProgram();
            glAttachShader(program, vs);
            glAttachShader(program, fs);
            glLinkProgram(program);
            GLint linked;
            glGetProgramiv(program, GL_LINK_STATUS, &linked);
            if (!linked) return 4;
            glUseProgram(program);
            glViewport(0, 0, 1920, 1080);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        glFinish();
        if (glGetError() != GL_NO_ERROR) return 4;
        fprintf(stderr, "GL=%s error=0x%x\n", glGetString(GL_RENDERER), glGetError());
        if (!useAtlas)
            CUDA(cuGraphicsGLRegisterImage(&resource, texture, GL_TEXTURE_2D, CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY));
        int result;
        if (argc > 3) {
            int fps = argc > 4 && argv[4][0] == '3' ? 30 : 60;
            result = encode(resource, device, argv[3], fps, 1280, 720, useAtlas ? texture : 0);
            if (!result && !getenv("VV_TEST_CUDA_BENCH")) result = encode(resource, device, argv[3], fps, 640, 360, useAtlas ? texture : 0);
            if (!result && !getenv("VV_TEST_CUDA_BENCH")) result = encode(resource, device, argv[3], fps, 1280, 720, useAtlas ? texture : 0);
        } else {
            CUDA(cuGraphicsMapResources(1, &resource, 0));
            CUarray array;
            CUDA(cuGraphicsSubResourceGetMappedArray(&array, resource, 0, 0));
            puts("CUDA can access GPU texture as array");
            CUDA(cuGraphicsUnmapResources(1, &resource, 0));
            result = 0;
        }
        if (!useAtlas) CUDA(cuGraphicsUnregisterResource(resource));
        CUDA(cuCtxPopCurrent(&context));
        av_buffer_unref(&device);
        return result;
    }
    CUDA(cuGraphicsEGLRegisterImage(&resource, image, CU_GRAPHICS_MAP_RESOURCE_FLAGS_READ_ONLY));
    CUeglFrame frame;
    CUDA(cuGraphicsResourceGetMappedEglFrame(&frame, resource, 0, 0));
    printf("CUDA mapped frame: type=%d format=%d %ux%u, pitch=%u, planes=%u\n", frame.frameType, frame.eglColorFormat, frame.width, frame.height, frame.pitch, frame.planeCount);
    CUDA(cuGraphicsUnregisterResource(resource));
    CUDA(cuCtxPopCurrent(&context));
    av_buffer_unref(&device);
    eglDestroyImage(display, image);
    eglTerminate(display);
    close(fd);
    gbm_bo_destroy(bo);
    gbm_device_destroy(gbm);
    close(drm);
}
