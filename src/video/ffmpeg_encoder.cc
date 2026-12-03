#include "video/ffmpeg_encoder.h"
#ifndef _WIN32
#include "video/cuda_nv12.h"
#endif

#include <api/video/encoded_image.h>
#include <api/video/i420_buffer.h>
#include <api/video/video_frame.h>
#include <modules/video_coding/codecs/h264/include/h264_globals.h>
#include <modules/video_coding/include/video_codec_interface.h>
#include <modules/video_coding/include/video_error_codes.h>
#include <rtc_base/time_utils.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

#include "common/log.h"
#include "common/platform.h"

namespace vv {

namespace {

constexpr int kPixFmtYuv420p = 0;
constexpr int kAverrorEagain = -11;
constexpr int kPictureTypeI = 1;
constexpr int kPacketFlagKey = 1;

// Leading fields of AVPacket / AVFrame, unchanged since FFmpeg 4 (checked against the headers): AVFrame has
// pict_type right after `format` from libavutil 60 on (key_frame was removed), after key_frame before; pts is
// at 136 in both layouts
struct AvPacketHead {
    void* buf;
    int64_t pts, dts;
    uint8_t* data;
    int size;
    int streamIndex;
    int flags;
};
struct AvFrameHead {
    uint8_t* data[8];
    int linesize[8];
    uint8_t** extendedData;
    int width, height;
    int nbSamples;
    int format;
};
constexpr size_t kFramePtsOffset = 136;

constexpr const char* kBundledFfmpeg = VV_LOCAL_LIBRARY("ffmpeg");

struct Api {
    std::string source;
    unsigned (*avutil_version)() = nullptr;
    const void* (*avcodec_find_encoder_by_name)(const char*) = nullptr;
    void* (*avcodec_alloc_context3)(const void*) = nullptr;
    int (*avcodec_open2)(void*, const void*, void**) = nullptr;
    void (*avcodec_free_context)(void**) = nullptr;
    int (*avcodec_send_frame)(void*, const void*) = nullptr;
    int (*avcodec_receive_packet)(void*, void*) = nullptr;
    void* (*av_packet_alloc)() = nullptr;
    void (*av_packet_free)(void**) = nullptr;
    void (*av_packet_unref)(void*) = nullptr;
    void* (*av_frame_alloc)() = nullptr;
    void (*av_frame_free)(void**) = nullptr;
    void (*av_frame_unref)(void*) = nullptr;
    int (*av_vesktop_pin_i420)(void*, void*, void (*)(void*), void (*)(void*, uint8_t*)) = nullptr;
    int (*av_opt_set)(void*, const char*, const char*, int) = nullptr;
    int (*av_opt_set_int)(void*, const char*, int64_t, int) = nullptr;
    void (*av_log_set_level)(int) = nullptr;
    // our FFmpeg only (scripts/vesktop_hw.c): VA-API needs frames in GPU surfaces, set up with FFmpeg's headers
    int (*av_vesktop_cuda_encoder_attach)(void*, void*) = nullptr;
    int (*av_vesktop_vaapi_open)(void*, int, int, const char*, char*, int) = nullptr;
    void (*av_log_set_callback)(void (*)(void*, int, const char*, va_list)) = nullptr;
    int (*av_log_format_line2)(void*, int, const char*, va_list, char*, int, int*) = nullptr;
    int (*av_strerror)(int, char*, size_t) = nullptr;
    int (*av_vesktop_vaapi_send)(void*, const void*) = nullptr;

    size_t pictTypeOffset = 120;

    bool Load(void* codec, void* util)
    {
#define VV_SYM(name, lib) name = reinterpret_cast<decltype(name)>(LibrarySymbol(lib, #name))
        VV_SYM(avcodec_find_encoder_by_name, codec);
        VV_SYM(avcodec_alloc_context3, codec);
        VV_SYM(avcodec_open2, codec);
        VV_SYM(avcodec_free_context, codec);
        VV_SYM(avcodec_send_frame, codec);
        VV_SYM(avcodec_receive_packet, codec);
        VV_SYM(av_packet_alloc, codec);
        VV_SYM(av_packet_free, codec);
        VV_SYM(av_packet_unref, codec);
        VV_SYM(avutil_version, util);
        VV_SYM(av_frame_alloc, util);
        VV_SYM(av_frame_free, util);
        VV_SYM(av_frame_unref, util);
        VV_SYM(av_vesktop_pin_i420, codec);
        VV_SYM(av_opt_set, util);
        VV_SYM(av_opt_set_int, util);
        VV_SYM(av_log_set_level, util);
        VV_SYM(av_vesktop_vaapi_open, codec);
        VV_SYM(av_vesktop_cuda_encoder_attach, codec);
        VV_SYM(av_vesktop_vaapi_send, codec);
        VV_SYM(av_log_set_callback, util);
        VV_SYM(av_log_format_line2, util);
        VV_SYM(av_strerror, util);
#undef VV_SYM
        if (!(avutil_version && avcodec_find_encoder_by_name && avcodec_alloc_context3 && avcodec_open2 && avcodec_free_context &&
              avcodec_send_frame && avcodec_receive_packet && av_packet_alloc && av_packet_free && av_packet_unref &&
              av_frame_alloc && av_frame_free && av_opt_set && av_opt_set_int))
            return false;
        unsigned major = avutil_version() >> 16;
        if (major < 56 || major > 61) return false; // AVFrame / AVPacket prefixes not checked for other versions
        pictTypeOffset = major >= 60 ? 120 : 124;
        return true;
    }
};

// FFmpeg's own messages (and through it libva's, AMF's, x264's, x265's) from warnings up into our log, as
// "ffmpeg: [h264_vaapi @ 0x…] …": the reason an encoder does not open or fails is there. A line repeated right away
// is counted, not written again; at most 500 lines a process (a failure on every frame would fill the log)
std::atomic<const Api*> gFfmpegLogApi{nullptr}; // whose av_log_format_line2 formats the lines
std::mutex gFfmpegLogMutex;
std::string gFfmpegLastLine;
int gFfmpegRepeats = 0, gFfmpegLines = 0;

void FfmpegLog(void* ptr, int level, const char* fmt, va_list args)
{
    if (level > 24) return; // AV_LOG_WARNING
    const Api* api = gFfmpegLogApi;
    char line[1024];
    thread_local int printPrefix = 1;
    if (api && api->av_log_format_line2) api->av_log_format_line2(ptr, level, fmt, args, line, sizeof(line), &printPrefix);
    else vsnprintf(line, sizeof(line), fmt, args);
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (!n) return;
    std::lock_guard lock(gFfmpegLogMutex);
    if (line == gFfmpegLastLine) {
        gFfmpegRepeats++;
        return;
    }
    if (gFfmpegRepeats) VV_LOGW("ffmpeg", "(the line before repeated %d times)", gFfmpegRepeats);
    gFfmpegRepeats = 0;
    gFfmpegLastLine = line;
    if (gFfmpegLines++ < 500) {
        if (level <= 16) VV_LOGE("ffmpeg", "%s", line);
        else VV_LOGW("ffmpeg", "%s", line);
    }
}

void SetUpLogging(Api* a)
{
    if (a->av_log_set_level) a->av_log_set_level(24); // AV_LOG_WARNING
    if (a->av_log_set_callback) {
        gFfmpegLogApi = a;
        a->av_log_set_callback(FfmpegLog);
    }
}

// Ours (scripts/build-ffmpeg.sh, next to the module) first, not isolated; else the newest system FFmpeg (9 … 4.4)
// that loads, isolated (RTLD_DEEPBIND) from Electron's libffmpeg
const Api* LoadApi()
{
    static const Api* api = []() -> const Api* {
        // one library with -Bsymbolic (scripts/build-ffmpeg.sh): not isolated, so malloc / free stay the process'
        if (void* h = OpenLibrary({kBundledFfmpeg}, false)) {
            auto* a = new Api();
            a->source = std::string(kBundledFfmpeg) + " (bundled)";
            if (a->Load(h, h)) {
                SetUpLogging(a);
                return a;
            }
            delete a;
        }
        for (int v : {63, 62, 61, 60, 59, 58}) {
#ifdef _WIN32
            // the FFmpeg DLLs shipped next to the module (scripts/build-ffmpeg.ps1), never one from PATH
            auto codec = "avcodec-" + std::to_string(v) + ".dll";
            std::string error;
            void* h = OpenLocalLibrary(codec.c_str(), nullptr, &error);
            // there but not loadable
            if (!h && error.rfind("cannot be loaded", 0) == 0) VV_LOGW("video", "%s %s", codec.c_str(), error.c_str());
            auto utilName = "avutil-" + std::to_string(v - 2) + ".dll";
#else
            auto codec = "libavcodec.so." + std::to_string(v);
            void* h = OpenLibrary({codec.c_str()}, true);
            auto utilName = "libavutil.so." + std::to_string(v - 2);
#endif
            if (!h) continue;
            void* util = LoadedLibrary(utilName.c_str());
            auto* a = new Api();
            a->source = codec;
            if (util && a->Load(h, util)) {
                SetUpLogging(a);
                return a;
            }
            delete a;
            CloseLibrary(h);
        }
        VV_LOGI("video", "no FFmpeg: H.264 / H.265 are not encoded");
        return nullptr;
    }();
    return api;
}

enum class Kind { Nvenc, Amf, Vaapi, Software };

struct Backend {
    const char* encoder;
    bool hardware;
    Kind kind;
    // FFmpeg sets the bitrate when it opens the encoder only: a new one (and a key frame) for a new bitrate
    bool reopenForBitrate;
};

// In order of preference: NVIDIA (NVENC), AMD on Windows (AMF, the BtbN build has it), AMD and Intel on Linux
// (VA-API, our build), the CPU. An encoder this FFmpeg lacks is not found and skipped
const std::vector<Backend>& Backends(EncodeCodec codec)
{
    static const std::vector<Backend> h264 = {{"h264_nvenc", true, Kind::Nvenc, false},
                                              {"h264_amf", true, Kind::Amf, true},
                                              {"h264_vaapi", true, Kind::Vaapi, true},
                                              {"libx264", false, Kind::Software, false}};
    static const std::vector<Backend> h265 = {{"hevc_nvenc", true, Kind::Nvenc, false},
                                              {"hevc_amf", true, Kind::Amf, true},
                                              {"hevc_vaapi", true, Kind::Vaapi, true},
                                              {"libx265", false, Kind::Software, true}};
    return codec == EncodeCodec::H264 ? h264 : h265;
}

const char* FamilyName(Kind kind)
{
    switch (kind) {
    case Kind::Nvenc: return "nvenc";
    case Kind::Amf: return "amf";
    case Kind::Vaapi: return "vaapi";
    case Kind::Software: return "software";
    }
    return "software";
}

// The DRM render node VA-API encoding worked on (VESKTOP_MEDIA_VAAPI_DEVICE picks one), found on the first open
std::mutex gVaapiDeviceMutex;
std::string gVaapiDevice;

std::vector<std::string> VaapiDevices()
{
    if (const char* env = getenv("VESKTOP_MEDIA_VAAPI_DEVICE"); env && *env) return {env};
    {
        std::lock_guard lock(gVaapiDeviceMutex);
        if (!gVaapiDevice.empty()) return {gVaapiDevice};
    }
    std::vector<std::string> devices;
    for (int i = 128; i < 140; i++) {
        std::string path = "/dev/dri/renderD" + std::to_string(i);
        if (FILE* f = fopen(path.c_str(), "r")) {
            fclose(f);
            devices.push_back(path);
        }
    }
    return devices;
}

std::mutex gPreferenceMutex;
// VESKTOP_MEDIA_ENCODER=hardware | software | an encoder's name, e.g. h264_vaapi (tests, troubleshooting)
std::string gPreference = [] {
    const char* env = getenv("VESKTOP_MEDIA_ENCODER");
    return std::string(env && *env ? env : "auto");
}();

std::mutex gTuningMutex;
EncoderTuning gTuning;
std::atomic<int> gTuningGeneration{0}; // an open encoder reopens when it changes

struct Params {
    int width, height, fps;
    int bitrate; // bps
    int keyframeInterval;
    EncoderTuning tuning;
};

// Encoder variants for comparisons (scripts and the encoder benchmark), unset in normal use:
// VESKTOP_MEDIA_NVENC_PRESET (p1 … p7, p6 by default), VESKTOP_MEDIA_NVENC_MULTIPASS (disabled, qres, fullres by default),
// VESKTOP_MEDIA_ENCODER_VBV (rate control buffer in seconds, 0.5 by default),
// VESKTOP_MEDIA_ENCODER_UNTRUSTED=1 (libwebrtc's frame dropper also for hardware encoders)
const char* EnvOr(const char* name, const char* fallback)
{
    const char* v = getenv(name);
    return v && *v ? v : fallback;
}

int BufferSize(int bitrate, int bufferMs)
{
    static const double fallback = atof(EnvOr("VESKTOP_MEDIA_ENCODER_VBV", "0.5"));
    double seconds = bufferMs > 0 ? bufferMs / 1000.0 : (fallback > 0 ? fallback : 0.5);
    return std::max(static_cast<int>(bitrate * seconds), 100000);
}

// The preset of each encoder for the user's choice (EncoderTuning::preset); "auto" is ours
const char* NvencPreset(const std::string& preset)
{
    if (preset == "speed") return "p3";
    if (preset == "balanced") return "p5";
    if (preset == "quality") return "p7";
    return EnvOr("VESKTOP_MEDIA_NVENC_PRESET", "p6");
}

const char* NvencMultipass(const std::string& preset)
{
    if (preset == "speed") return "disabled";
    if (preset == "balanced") return "qres";
    if (preset == "quality") return "fullres";
    return EnvOr("VESKTOP_MEDIA_NVENC_MULTIPASS", "fullres");
}

std::string ErrorText(const Api* api, int rc)
{
    char text[128] = {};
    if (!api->av_strerror || api->av_strerror(rc, text, sizeof(text)) < 0) snprintf(text, sizeof(text), "error %d", rc);
    return text;
}

void* OpenContextOn(const Api* api, const Backend& b, EncodeCodec codec, const Params& p, const char* device, void* cudaPool = nullptr);

// Opens an encoder context with our low latency settings; null when it doesn't open (no GPU, driver, …). VA-API:
// on the first render node it opens on
void* OpenContextTuned(const Api* api, const Backend& b, EncodeCodec codec, const Params& p);

// The user's tuning first; when the encoder does not open with it (an option this GPU or FFmpeg lacks, such as
// NVENC's temporal AQ), ours
void* OpenContext(const Api* api, const Backend& b, EncodeCodec codec, const Params& p)
{
    if (void* ctx = OpenContextTuned(api, b, codec, p)) return ctx;
    const EncoderTuning ours;
    if (p.tuning.preset == ours.preset && p.tuning.aq == ours.aq && p.tuning.bufferMs == ours.bufferMs) return nullptr;
    VV_LOGW("video", "%s: does not open with the tuning (preset %s, aq %s, buffer %d ms), opening without it", b.encoder,
            p.tuning.preset.c_str(), p.tuning.aq.c_str(), p.tuning.bufferMs);
    Params plain = p;
    plain.tuning = ours;
    return OpenContextTuned(api, b, codec, plain);
}

void* OpenContextTuned(const Api* api, const Backend& b, EncodeCodec codec, const Params& p)
{
    if (b.kind != Kind::Vaapi) return OpenContextOn(api, b, codec, p, nullptr);
    if (!api->av_vesktop_vaapi_open || !api->av_vesktop_vaapi_send) return nullptr; // a system FFmpeg
    for (auto& device : VaapiDevices()) {
        if (void* ctx = OpenContextOn(api, b, codec, p, device.c_str())) {
            std::lock_guard lock(gVaapiDeviceMutex);
            if (gVaapiDevice != device) VV_LOGI("video", "%s on %s", b.encoder, device.c_str());
            gVaapiDevice = device;
            return ctx;
        }
    }
    return nullptr;
}

void* OpenContextOn(const Api* api, const Backend& b, EncodeCodec codec, const Params& p, const char* device, void* cudaPool)
{
    const void* enc = api->avcodec_find_encoder_by_name(b.encoder);
    if (!enc) return nullptr;
    void* ctx = api->avcodec_alloc_context3(enc);
    if (!ctx) return nullptr;
    auto set = [&](const char* k, const char* v) { return api->av_opt_set(ctx, k, v, 1 /* AV_OPT_SEARCH_CHILDREN */) >= 0; };
    auto seti = [&](const char* k, int64_t v) { return api->av_opt_set_int(ctx, k, v, 1) >= 0; };
    char size[32];
    snprintf(size, sizeof(size), "%dx%d", p.width, p.height);
    set("video_size", size);
    set("pixel_format", "yuv420p");
    char tb[32];
    // In frames: NVENC and x265 take their frame rate, and with it each frame's share of the bitrate, from the time
    // base when it is not given otherwise (AVCodecContext::framerate has no option). A 1/90000 time base (the RTP
    // clock) made them budget for 90000 frames a second: a fraction of the bitrate and a blurred picture on motion
    snprintf(tb, sizeof(tb), "1/%d", std::max(1, p.fps));
    set("time_base", tb);
    seti("b", p.bitrate);
    seti("maxrate", p.bitrate);
    // half a second by default: few spikes, quick to react; a longer one lets motion take more bits for a moment
    seti("bufsize", BufferSize(p.bitrate, p.tuning.bufferMs));
    seti("g", p.keyframeInterval);
    seti("bf", 0); // B-frames add a frame of delay each
    set("forced-idr", "1");
    if (b.kind == Kind::Nvenc) {
        // p6 with a full resolution first pass, as Discord's own encoder for H.265: less blur on motion at the same
        // bitrate (docs/05-video-send.md). Newer presets p1 … p7 with tune ll; FFmpeg < 4.3 knows only the old names
        if (!set("preset", NvencPreset(p.tuning.preset)) || !set("tune", "ll")) set("preset", "llhq");
        set("multipass", NvencMultipass(p.tuning.preset));
        // adaptive quantization: more bits where the eye notices (flat areas, still parts), off by default
        if (p.tuning.aq == "on") {
            set("spatial-aq", "1");
            set("temporal-aq", "1");
        }
        set("rc", "cbr");
        set("zerolatency", "1");
        set("delay", "0");
        if (codec == EncodeCodec::H264) set("profile", "high");
    } else if (b.kind == Kind::Amf) {
        // low latency usage, the best quality preset, constant bitrate; a requested key frame is an IDR with its
        // parameter sets (forced_idr), and they also come before every periodic one
        set("usage", "lowlatency");
        const auto& preset = p.tuning.preset;
        set("quality", preset == "speed" ? "speed" : preset == "balanced" ? "balanced" : "quality");
        set("rc", "cbr");
        if (p.tuning.aq != "auto") set("vbaq", p.tuning.aq == "on" ? "1" : "0");
        set("latency", "1");
        set("forced_idr", "1");
        if (codec == EncodeCodec::H264) {
            set("profile", "high");
            seti("header_spacing", p.keyframeInterval);
        } else {
            set("header_insertion_mode", "idr");
        }
    } else if (b.kind == Kind::Vaapi) {
        // constant bitrate, one frame in flight; the parameter sets come with every IDR (FFmpeg's VA-API encoders
        // write them as packed headers), a requested key frame (pict_type I) becomes an IDR
        set("rc_mode", "CBR");
        set("async_depth", "1");
        if (codec == EncodeCodec::H264) set("profile", "high");
        // the driver's quality level, 1 the best (FFmpeg takes the driver's slowest one above its range); no AQ
        const auto& preset = p.tuning.preset;
        if (preset != "auto") seti("compression_level", preset == "quality" ? 1 : preset == "balanced" ? 4 : 7);
        char vendor[256] = {};
        if (int rc = api->av_vesktop_vaapi_open(ctx, p.width, p.height, device, vendor, sizeof(vendor)); rc < 0) {
            VV_LOGI("video", "%s: no VA-API device on %s (%s)", b.encoder, device ? device : "default", ErrorText(api, rc).c_str());
            api->avcodec_free_context(&ctx);
            return nullptr;
        }
        VV_LOGI("video", "%s: VA-API driver on %s: %s", b.encoder, device ? device : "default", vendor);
    } else if (codec == EncodeCodec::H264) {
        const auto& preset = p.tuning.preset;
        set("preset", preset == "speed" ? "superfast" : preset == "quality" ? "fast" : "veryfast");
        set("tune", "zerolatency");
        set("profile", "high");
        if (p.tuning.aq != "auto") set("aq-mode", p.tuning.aq == "on" ? "variance" : "none");
        set("threads", "0");
        // SPS / PPS before every key frame (a viewer joining needs them); Annex B is FFmpeg's default
        set("x264-params", "repeat-headers=1:nal-hrd=none");
    } else {
        const auto& preset = p.tuning.preset;
        set("preset", preset == "speed" ? "ultrafast" : preset == "quality" ? "veryfast" : "superfast");
        set("tune", "zerolatency");
        set("threads", "0");
        std::string params = "repeat-headers=1:log-level=error";
        if (p.tuning.aq != "auto") params += p.tuning.aq == "on" ? ":aq-mode=2" : ":aq-mode=0";
        set("x265-params", params.c_str());
    }
    if (cudaPool && (!api->av_vesktop_cuda_encoder_attach || api->av_vesktop_cuda_encoder_attach(ctx, cudaPool) < 0)) {
        api->avcodec_free_context(&ctx);
        return nullptr;
    }
    if (int rc = api->avcodec_open2(ctx, enc, nullptr); rc < 0) {
        // FFmpeg's own message, the reason, is in the log right before (ffmpeg: …)
        VV_LOGI("video", "%s: does not open at %dx%d (%s)", b.encoder, p.width, p.height, ErrorText(api, rc).c_str());
        api->avcodec_free_context(&ctx);
        return nullptr;
    }
    return ctx;
}

// Whether a backend really works here: opened once on a small picture, the result cached
bool Works(const Api* api, const Backend& b, EncodeCodec codec)
{
    static std::mutex mutex;
    static std::map<std::string, bool> cache;
    std::lock_guard lock(mutex);
    auto it = cache.find(b.encoder);
    if (it != cache.end()) return it->second;
    void* ctx = OpenContext(api, b, codec, {256, 144, 30, 300000, 300});
    bool ok = ctx != nullptr;
    if (ctx) api->avcodec_free_context(&ctx);
    cache[b.encoder] = ok;
    VV_LOGI("video", "encoder %s (%s): %s", b.encoder, api->source.c_str(), ok ? "available" : "not available");
    return ok;
}

const Backend* PickBackend(EncodeCodec codec)
{
    const Api* api = LoadApi();
    if (!api) return nullptr;
    std::string pref = EncoderPreference();
    // a named encoder (VESKTOP_MEDIA_ENCODER) or a family (the setting) first
    for (auto& b : Backends(codec))
        if ((pref == b.encoder || (b.kind != Kind::Software && pref == FamilyName(b.kind))) && Works(api, b, codec)) return &b;
    for (auto& b : Backends(codec)) {
        if (pref == "hardware" && !b.hardware) continue;
        if (pref == "software" && b.hardware) continue;
        if (Works(api, b, codec)) return &b;
    }
    // a preference that can't be met falls back to whatever works
    if (pref != "auto")
        for (auto& b : Backends(codec))
            if (Works(api, b, codec)) return &b;
    return nullptr;
}

std::mutex encoderModesMutex;
std::vector<ObservedEncoderMode> encoderModes[2];

auto& ModesFor(EncodeCodec codec)
{
    return encoderModes[codec == EncodeCodec::H264 ? 0 : 1];
}

void RecordEncoderMode(EncodeCodec codec, ObservedEncoderMode mode)
{
    std::lock_guard lock(encoderModesMutex);
    auto& modes = ModesFor(codec);
    auto existing = std::find(modes.begin(), modes.end(), mode);
    if (existing != modes.end()) modes.erase(existing);
    if (modes.size() == 32) modes.erase(modes.begin());
    modes.push_back(std::move(mode));
}

class FfmpegEncoder : public webrtc::VideoEncoder {
public:
    FfmpegEncoder(const Api* api, const Backend* backend, EncodeCodec codec, std::function<void()> onExhausted)
        : api_(api), backend_(backend), initialBackend_(backend), codec_(codec), onExhausted_(std::move(onExhausted)) {}
    ~FfmpegEncoder() override { Release(); }

    int InitEncode(const webrtc::VideoCodec* settings, const Settings&) override
    {
        if (!settings || settings->width < 2 || settings->height < 2) return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
        failedBackends_.clear();
        pendingBitrate_ = 0;
        params_.width = settings->width & ~1;
        params_.height = settings->height & ~1;
        cudaRetryAt_ = {};
        nativeWidth_ = params_.width;
        nativeHeight_ = params_.height;
        params_.fps = settings->maxFramerate > 0 ? static_cast<int>(settings->maxFramerate) : 30;
        params_.bitrate = std::max(100, static_cast<int>(settings->startBitrate)) * 1000;
        // a key frame on request (PLI) and every 60 s otherwise
        params_.keyframeInterval = params_.fps * 60;
        tuningGeneration_ = gTuningGeneration.load();
        params_.tuning = GetEncoderTuning();
        return Open() ? WEBRTC_VIDEO_CODEC_OK : WEBRTC_VIDEO_CODEC_ERROR;
    }

    int32_t RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback* callback) override
    {
        callback_ = callback;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t Release() override
    {
        CloseContext();
        if (frame_) api_->av_frame_free(&frame_);
        if (packet_) api_->av_packet_free(&packet_);
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t Encode(const webrtc::VideoFrame& frame, const std::vector<webrtc::VideoFrameType>* types) override
    {
        if (!ctx_ || !callback_) return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
        auto buffer = frame.video_frame_buffer();
        void* gpuPool = nullptr;
        const void* gpuPoolId = nullptr;
#ifndef _WIN32
        auto* cuda = dynamic_cast<CudaNv12Buffer*>(buffer.get());
        // Simulcast may pass native frames through unscaled. Each encoder
        // owns the resolution WebRTC assigned to that layer.
        if (cuda && nativeWidth_ > 0 && nativeHeight_ > 0 &&
            (buffer->width() != nativeWidth_ || buffer->height() != nativeHeight_)) {
            buffer = buffer->Scale(nativeWidth_, nativeHeight_);
            if (!buffer) return WEBRTC_VIDEO_CODEC_ERROR;
            cuda = dynamic_cast<CudaNv12Buffer*>(buffer.get());
        }
        if (cuda && CudaCaptureEnabled() && Clock::now() >= cudaRetryAt_ && CudaBackend() && api_->av_vesktop_cuda_encoder_attach) {
            gpuPool = cuda->Pool();
            gpuPoolId = cuda->PoolId();
        }
#endif
        const int w = buffer->width() & ~1, h = buffer->height() & ~1;
        const int generation = gTuningGeneration.load();
        const bool reconfigure = w != params_.width || h != params_.height || generation != tuningGeneration_;
        if (reconfigure || gpuPoolId != cudaPoolId_) {
            params_.width = w;
            params_.height = h;
            if (generation != tuningGeneration_) {
                tuningGeneration_ = generation;
                params_.tuning = GetEncoderTuning();
            }
            if (!Open(gpuPool, gpuPoolId, !reconfigure)) return WEBRTC_VIDEO_CODEC_ERROR;
        }
        const auto convertStart = TimingStart();
        auto i420 = cudaPoolId_ ? nullptr : buffer->ToI420();
        const auto convertUs = ElapsedUs(convertStart);
        if (!cudaPoolId_ && !i420) return WEBRTC_VIDEO_CODEC_ERROR;
        if (pendingBitrate_ > 0 && !ApplyBitrate()) return WEBRTC_VIDEO_CODEC_ERROR;

        bool key = forceKey_.exchange(false);
        if (types)
            for (auto t : *types) key |= t == webrtc::VideoFrameType::kVideoFrameKey;

        if (i420) {
            auto* f = static_cast<AvFrameHead*>(frame_);
            f->data[0] = const_cast<uint8_t*>(i420->DataY());
            f->data[1] = const_cast<uint8_t*>(i420->DataU());
            f->data[2] = const_cast<uint8_t*>(i420->DataV());
            f->linesize[0] = i420->StrideY();
            f->linesize[1] = i420->StrideU();
            f->linesize[2] = i420->StrideV();
            f->width = w;
            f->height = h;
            f->format = kPixFmtYuv420p;
        }
        // pts: the RTP timestamp (90 kHz), unwrapped, in frames of the time base; increasing, so frames that come
        // faster than the frame rate still get their own
        uint32_t ts = frame.rtp_timestamp();
        if (havePts_) rtpUnwrapped_ += static_cast<uint32_t>(ts - lastRtp_);
        lastRtp_ = ts;
        int64_t pts = rtpUnwrapped_ * openFps_ / 90000;
        if (havePts_ && pts <= lastPts_) pts = lastPts_ + 1;
        havePts_ = true;
        lastPts_ = pts;
        *reinterpret_cast<int64_t*>(reinterpret_cast<uint8_t*>(frame_) + kFramePtsOffset) = pts;
        *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(frame_) + api_->pictTypeOffset) = key ? kPictureTypeI : 0;

        // Bundled libx264 and NVENC read the caller's planes. Refcounting
        // avoids libavcodec's copy before NVENC's own input-buffer upload.
        const bool supportsPinnedInput = backend_->kind == Kind::Nvenc || std::strcmp(backend_->encoder, "libx264") == 0;
        const bool pinned = i420 && supportsPinnedInput && api_->av_vesktop_pin_i420 && api_->av_frame_unref &&
                      api_->av_vesktop_pin_i420(
                          frame_, i420.get(),
                          [](void* p) { static_cast<webrtc::I420BufferInterface*>(p)->AddRef(); },
                          [](void* p, uint8_t*) { static_cast<webrtc::I420BufferInterface*>(p)->Release(); }) == 0;
        const auto sendStart = TimingStart();
        int rc;
#ifndef _WIN32
        if (cudaPoolId_)
            rc = cuda->Send(ctx_, pts, key);
        else
#endif
            rc = backend_->kind == Kind::Vaapi ? api_->av_vesktop_vaapi_send(ctx_, frame_) : api_->avcodec_send_frame(ctx_, frame_);
        if (rc == 0) contextHasFrames_ = true;
        if (timingEnabled_) {
            timing_.convertUs += convertUs;
            timing_.sendUs += ElapsedUs(sendStart);
            ++timing_.submitted;
            timing_.sendAgain += rc == kAverrorEagain;
            if (rc == 0 && cudaPoolId_) ++timing_.acceptedCudaFrames;
            if (rc == 0 && i420) {
                const auto bytes = static_cast<uint64_t>(w) * h * 3 / 2;
                timing_.acceptedI420Bytes += bytes;
                if (pinned) timing_.referencedI420Bytes += bytes;
            }
        }
        if (pinned) api_->av_frame_unref(frame_);
        if (rc < 0 && rc != kAverrorEagain) {
            if (errors_++ < 5) VV_LOGW("video", "%s: encoding failed (%s)", backend_->encoder, ErrorText(api_, rc).c_str());
            return Recover();
        }
        const bool inputRejected = rc == kAverrorEagain;
        bool receivedPacket = false;
        FrameMetadata current{pts, ts, frame.render_time_ms(), frame.rotation(), sendStart};
        if (rc == 0) {
            if (pendingFrames_.size() == 64) {
                pendingFrames_.pop_front();
                if (timingEnabled_) ++timing_.metadataEvictions;
            }
            pendingFrames_.push_back(current);
            if (timingEnabled_)
                timing_.pendingPeak = std::max(timing_.pendingPeak, static_cast<unsigned>(pendingFrames_.size()));
        } else if (key) {
            forceKey_ = true;
        }
        for (;;) {
            const auto receiveStart = TimingStart();
            rc = api_->avcodec_receive_packet(ctx_, packet_);
            if (timingEnabled_) {
                timing_.receiveUs += ElapsedUs(receiveStart);
                ++timing_.receiveCalls;
                if (rc == 0) ++timing_.packets;
            }
            if (rc != 0) break;
            receivedPacket = true;
            auto* p = static_cast<AvPacketHead*>(packet_);
            auto metadata = current;
            auto it = std::find_if(pendingFrames_.begin(), pendingFrames_.end(),
                                   [pts = p->pts](const FrameMetadata& m) { return m.pts == pts; });
            if (it != pendingFrames_.end()) {
                metadata = *it;
                pendingFrames_.erase(it);
                if (timingEnabled_) {
                    const auto elapsed = ElapsedUs(metadata.sendStarted);
                    ++timing_.matchedPackets;
                    timing_.matchedLatencyUs += elapsed;
                    timing_.matchedLatencyMaxUs = std::max(timing_.matchedLatencyMaxUs, elapsed);
                }
            }
            webrtc::EncodedImage image;
            image.SetEncodedData(webrtc::EncodedImageBuffer::Create(p->data, p->size));
            image.SetRtpTimestamp(metadata.rtp);
            image.capture_time_ms_ = metadata.captureTimeMs;
            image._encodedWidth = w;
            image._encodedHeight = h;
            image._frameType = (p->flags & kPacketFlagKey) ? webrtc::VideoFrameType::kVideoFrameKey : webrtc::VideoFrameType::kVideoFrameDelta;
            image.rotation_ = metadata.rotation;
            webrtc::CodecSpecificInfo info;
            info.codecType = codec_ == EncodeCodec::H264 ? webrtc::kVideoCodecH264 : webrtc::kVideoCodecH265;
            if (codec_ == EncodeCodec::H264) {
                info.codecSpecific.H264.packetization_mode = webrtc::H264PacketizationMode::NonInterleaved;
                info.codecSpecific.H264.temporal_idx = webrtc::kNoTemporalIdx;
                info.codecSpecific.H264.idr_frame = image.IsKey();
                info.codecSpecific.H264.base_layer_sync = false;
            }
            if (p->size > 0 && !observedMode_) {
                RecordEncoderMode(codec_, {backend_->encoder, w, h, openFps_});
                observedMode_ = true;
            }
            callback_->OnEncodedImage(image, &info);
            api_->av_packet_unref(packet_);
        }
        // EAGAIN: wants the next frame; anything else is a failure of the encoder (a driver error)
        if (rc != kAverrorEagain) {
            if (errors_++ < 5)
                VV_LOGW("video", "%s: no packet (%s)", backend_->encoder, ErrorText(api_, rc).c_str());
            return Recover();
        }
        // Backpressure is transient if receive drains a packet. Repeated
        // EAGAIN on both operations makes no progress and stalls the layer.
        if (!inputRejected || receivedPacket) {
            stalledSends_ = 0;
        } else if (++stalledSends_ >= 8) {
            VV_LOGW("video", "%s: no progress after %u rejected input frames", backend_->encoder, stalledSends_);
            return Recover();
        }
        return WEBRTC_VIDEO_CODEC_OK;
    }

    void SetRates(const RateControlParameters& rates) override
    {
        int bps = static_cast<int>(rates.bitrate.get_sum_bps());
        if (bps <= 0) return;
        if (backend_->reopenForBitrate) {
            // every change is a new encoder and a key frame: follow a drop of more than 15 % at once (the pacer
            // would hold back what the encoder makes beyond the estimate), a rise of more than 25 % at most every 3 s
            int64_t now = webrtc::TimeMillis();
            if (bps < params_.bitrate * 85 / 100 || (bps > params_.bitrate * 125 / 100 && now - lastReopenMs_ >= 3000))
                pendingBitrate_ = bps;
        } else if (std::abs(bps - params_.bitrate) * 10 > params_.bitrate) {
            pendingBitrate_ = bps; // only noticeable changes
        }
        if (rates.framerate_fps > 1) params_.fps = static_cast<int>(rates.framerate_fps + 0.5);
    }

    EncoderInfo GetEncoderInfo() const override
    {
        EncoderInfo info;
        info.implementation_name = std::string("FFmpeg ") + backend_->encoder;
        info.is_hardware_accelerated = backend_->hardware;
#ifndef _WIN32
        info.supports_native_handle = CudaBackend() != nullptr;
#endif
        static const bool untrusted = getenv("VESKTOP_MEDIA_ENCODER_UNTRUSTED") != nullptr;
        info.has_trusted_rate_controller = backend_->hardware && !untrusted;
        info.requested_resolution_alignment = 2;
        info.scaling_settings = webrtc::VideoEncoder::ScalingSettings::kOff; // no QP reported
        return info;
    }

private:
    using Clock = std::chrono::steady_clock;
    Clock::time_point TimingStart() const { return timingEnabled_ ? Clock::now() : Clock::time_point{}; }
    long long ElapsedUs(Clock::time_point start) const
    {
        return timingEnabled_ ? std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count() : 0;
    }

    struct FrameMetadata {
        int64_t pts;
        uint32_t rtp;
        int64_t captureTimeMs;
        webrtc::VideoRotation rotation;
        Clock::time_point sendStarted;
    };

    // Ends the encoder's stream and takes what it still holds before freeing it: a hardware encoder's driver threads
    // finish with the session first (one crash was in NVIDIA's libnvcuvid, a few seconds after a session was freed
    // while another one ran)
    void CloseContext()
    {
        const auto pendingAtClose = pendingFrames_.size();
        pendingFrames_.clear();
        if (!ctx_) return;
        if (timing_.submitted) {
            VV_LOGI("video", "encoder timing %s: submitted=%u packets=%u receiveCalls=%u convertUs=%lld sendUs=%lld receiveUs=%lld acceptedI420Bytes=%llu referencedI420Bytes=%llu "
                             "sendAgain=%u pendingPeak=%u pendingAtClose=%zu metadataEvictions=%u matchedPackets=%u "
                             "matchedLatencyUs=%lld matchedLatencyMaxUs=%lld",
                    backend_->encoder, timing_.submitted, timing_.packets, timing_.receiveCalls,
                    timing_.convertUs, timing_.sendUs, timing_.receiveUs,
                    static_cast<unsigned long long>(timing_.acceptedI420Bytes),
                    static_cast<unsigned long long>(timing_.referencedI420Bytes), timing_.sendAgain, timing_.pendingPeak,
                    pendingAtClose, timing_.metadataEvictions, timing_.matchedPackets, timing_.matchedLatencyUs,
                    timing_.matchedLatencyMaxUs);
            if (backend_->kind == Kind::Nvenc)
                VV_LOGI("video", "NVENC input %s %dx%d: CUDA frames=%u I420 bytes accepted=%llu",
                        backend_->encoder, openWidth_, openHeight_, timing_.acceptedCudaFrames,
                        static_cast<unsigned long long>(timing_.acceptedI420Bytes));
            timing_ = {};
        }
        // A resize can replace a freshly opened context before its first frame.
        // FFmpeg 7.1 VA-API dereferences pic_end when draining an empty queue.
        if (contextHasFrames_) {
            int rc = api_->avcodec_send_frame(ctx_, nullptr);
            if (rc >= 0 && packet_)
                for (int i = 0; i < 64 && api_->avcodec_receive_packet(ctx_, packet_) == 0; i++) api_->av_packet_unref(packet_);
            contextHasFrames_ = false;
        }
        api_->avcodec_free_context(&ctx_);
    }

    int32_t Recover()
    {
        if (cudaPoolId_) {
            cudaRetryAt_ = Clock::now() + std::chrono::seconds(5);
            VV_LOGW("video", "%s: CUDA frame encoding failed, using hybrid input", backend_->encoder);
            return Open() ? WEBRTC_VIDEO_CODEC_OK : WEBRTC_VIDEO_CODEC_ERROR;
        }
        failedBackends_.push_back(backend_);
        // The failed frame is dropped. Open() requests an IDR on the next frame.
        return Open() ? WEBRTC_VIDEO_CODEC_OK : WEBRTC_VIDEO_CODEC_ERROR;
    }

    const Backend* CudaBackend() const
    {
        if (backend_->kind == Kind::Nvenc) return backend_;
        return initialBackend_->kind == Kind::Nvenc ? initialBackend_ : nullptr;
    }

    bool Open(void* cudaPool = nullptr, const void* cudaPoolId = nullptr, bool keepFallbackOnFailure = false)
    {
        const auto* cudaBackend = cudaPool ? CudaBackend() : nullptr;
        // Leave software encoding in place while testing a recovered device.
        // Active NVENC is closed first so it does not count against the GPU's session limit.
        const bool preserveContext = cudaBackend && backend_ != cudaBackend && keepFallbackOnFailure;
        if (!preserveContext) CloseContext();
        if (cudaBackend) {
            auto* next = OpenContextOn(api_, *cudaBackend, codec_, params_, nullptr, cudaPool);
            if (next) {
                if (preserveContext) CloseContext();
                ctx_ = next;
                backend_ = cudaBackend;
                std::erase(failedBackends_, cudaBackend);
                cudaPoolId_ = cudaPoolId;
            } else {
                cudaRetryAt_ = Clock::now() + std::chrono::seconds(5);
                VV_LOGW("video", "%s: cannot open with CUDA frames, continuing with CPU-backed input", cudaBackend->encoder);
                if (preserveContext && ctx_) return true;
            }
        }
        if (!ctx_) cudaPoolId_ = nullptr;
        auto tryOpen = [&](const Backend& candidate) {
            if (std::find(failedBackends_.begin(), failedBackends_.end(), &candidate) != failedBackends_.end()) return false;
            ctx_ = OpenContext(api_, candidate, codec_, params_);
            if (!ctx_) {
                failedBackends_.push_back(&candidate);
                return false;
            }
            if (backend_ != &candidate)
                VV_LOGW("video", "encoder fallback: %s -> %s", backend_->encoder, candidate.encoder);
            backend_ = &candidate;
            return true;
        };
        if (!ctx_ && !tryOpen(*backend_)) {
            for (const auto& candidate : Backends(codec_))
                if (tryOpen(candidate)) break;
        }
        if (!ctx_) {
            VV_LOGE("video", "no encoder for %s at %dx%d", codec_ == EncodeCodec::H264 ? "H264" : "H265",
                    params_.width, params_.height);
            if (onExhausted_) onExhausted_();
            return false;
        }
        if (!frame_) frame_ = api_->av_frame_alloc();
        if (!packet_) packet_ = api_->av_packet_alloc();
        if (!frame_ || !packet_) {
            Release();
            return false;
        }
        forceKey_ = true;
        openWidth_ = params_.width;
        openHeight_ = params_.height;
        openFps_ = std::max(1, params_.fps);
        observedMode_ = false;
        stalledSends_ = 0;
        havePts_ = false; // a new encoder starts its timestamps again
        rtpUnwrapped_ = 0;
        VV_LOGI("video", "%s: %s pipeline, %dx%d @ %d, %d kbit/s, preset %s, aq %s, buffer %d ms", backend_->encoder,
                cudaPoolId_ ? "CUDA NV12" : backend_->hardware ? "hybrid" : "software", params_.width,
                params_.height, params_.fps, params_.bitrate / 1000, params_.tuning.preset.c_str(),
                params_.tuning.aq.c_str(), params_.tuning.bufferMs);
        return true;
    }

    bool ApplyBitrate()
    {
        params_.bitrate = pendingBitrate_;
        pendingBitrate_ = 0;
        if (backend_->reopenForBitrate) {
            // no reconfiguration in FFmpeg's libx265, AMF and VA-API encoders: a new encoder (and a key frame)
            lastReopenMs_ = webrtc::TimeMillis();
            return Open();
        }
        // libx264 and nvenc pick the new rate up on the next frame (x264_encoder_reconfig / NVENC reconfigure)
        api_->av_opt_set_int(ctx_, "b", params_.bitrate, 0);
        api_->av_opt_set_int(ctx_, "maxrate", params_.bitrate, 0);
        api_->av_opt_set_int(ctx_, "bufsize", BufferSize(params_.bitrate, params_.tuning.bufferMs), 0);
        return true;
    }

    const Api* api_;
    const Backend* backend_;
    const Backend* const initialBackend_;
    EncodeCodec codec_;
    std::function<void()> onExhausted_;
    Params params_{};
    std::vector<const Backend*> failedBackends_;
    std::deque<FrameMetadata> pendingFrames_;
    const void* cudaPoolId_ = nullptr;
    Clock::time_point cudaRetryAt_{};
    int nativeWidth_ = 0, nativeHeight_ = 0;
    void* ctx_ = nullptr;
    bool contextHasFrames_ = false;
    void* frame_ = nullptr;
    void* packet_ = nullptr;
    webrtc::EncodedImageCallback* callback_ = nullptr;
    std::atomic<bool> forceKey_{false};
    int pendingBitrate_ = 0;
    bool havePts_ = false;
    uint32_t lastRtp_ = 0;
    int64_t rtpUnwrapped_ = 0;
    int64_t lastPts_ = 0;
    bool observedMode_ = false;
    int openWidth_ = 0, openHeight_ = 0;
    int openFps_ = 30; // the time base of the open encoder: 1/openFps_
    int64_t lastReopenMs_ = 0;
    int tuningGeneration_ = 0;
    int errors_ = 0;
    unsigned stalledSends_ = 0;
    const bool timingEnabled_ = [] {
        const char* value = std::getenv("VESKTOP_MEDIA_ENCODER_TIMING");
        return value && std::strcmp(value, "1") == 0;
    }();
    struct {
        unsigned submitted = 0;
        unsigned packets = 0;
        unsigned receiveCalls = 0;
        unsigned sendAgain = 0, pendingPeak = 0, metadataEvictions = 0, matchedPackets = 0;
        long long matchedLatencyUs = 0, matchedLatencyMaxUs = 0;
        unsigned acceptedCudaFrames = 0;
        uint64_t acceptedI420Bytes = 0;
        uint64_t referencedI420Bytes = 0;
        long long convertUs = 0;
        long long sendUs = 0;
        long long receiveUs = 0;
    } timing_;
};

} // namespace

void SetEncoderPreference(const std::string& preference)
{
    std::lock_guard lock(gPreferenceMutex);
    static const char* kKnown[] = {"auto", "hardware", "software", "nvenc", "amf", "vaapi"};
    gPreference = "auto";
    for (const char* k : kKnown)
        if (preference == k) gPreference = k;
    VV_LOGI("video", "encoder preference: %s", gPreference.c_str());
}

void SetEncoderTuning(const EncoderTuning& tuning)
{
    auto pick = [](const std::string& v, std::initializer_list<const char*> known) {
        for (const char* k : known)
            if (v == k) return std::string(k);
        return std::string("auto");
    };
    EncoderTuning t;
    t.preset = pick(tuning.preset, {"auto", "speed", "balanced", "quality"});
    t.aq = pick(tuning.aq, {"auto", "on", "off"});
    t.bufferMs = tuning.bufferMs > 0 ? std::clamp(tuning.bufferMs, 100, 5000) : 0;
    {
        std::lock_guard lock(gTuningMutex);
        if (t.preset == gTuning.preset && t.aq == gTuning.aq && t.bufferMs == gTuning.bufferMs) return;
        gTuning = t;
    }
    gTuningGeneration++;
    VV_LOGI("video", "encoder tuning: preset %s, aq %s, buffer %d ms", t.preset.c_str(), t.aq.c_str(), t.bufferMs);
}

EncoderTuning GetEncoderTuning()
{
    std::lock_guard lock(gTuningMutex);
    return gTuning;
}

std::string EncoderPreference()
{
    std::lock_guard lock(gPreferenceMutex);
    return gPreference;
}

bool FfmpegCanEncode(EncodeCodec codec)
{
    return PickBackend(codec) != nullptr;
}

std::string FfmpegEncoderName(EncodeCodec codec)
{
    auto* b = PickBackend(codec);
    return b ? b->encoder : "";
}

std::vector<WorkingEncoder> FfmpegWorkingEncoders(EncodeCodec codec)
{
    std::vector<WorkingEncoder> list;
    const Api* api = LoadApi();
    if (!api) return list;
    for (auto& b : Backends(codec))
        if (Works(api, b, codec)) list.push_back({b.encoder, FamilyName(b.kind)});
    return list;
}

std::vector<ObservedEncoderMode> FfmpegObservedEncoderModes(EncodeCodec codec)
{
    std::lock_guard lock(encoderModesMutex);
    return ModesFor(codec);
}

std::unique_ptr<webrtc::VideoEncoder> CreateFfmpegEncoder(EncodeCodec codec, std::function<void()> onExhausted)
{
    auto* b = PickBackend(codec);
    if (!b) return nullptr;
    return std::make_unique<FfmpegEncoder>(LoadApi(), b, codec, std::move(onExhausted));
}

} // namespace vv
