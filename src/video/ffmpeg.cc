#include "video/ffmpeg.h"

#include <api/make_ref_counted.h>
#include <api/video/i420_buffer.h>
#include <api/video/video_frame.h>
#include <common_video/h264/h264_bitstream_parser.h>
#include <common_video/h265/h265_bitstream_parser.h>
#include <common_video/include/video_frame_buffer.h>
#include <modules/video_coding/include/video_error_codes.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <tuple>
#include <mutex>
#include <libyuv/convert.h>
#include <functional>
#include <vector>

#include "common/log.h"
#include "common/platform.h"

namespace vv {

namespace {

// Decoders are looked up by name: codec ids are not stable across FFmpeg versions (173 is HEVC in
// FFmpeg 4, "fic" in FFmpeg 9)
constexpr const char* kH264 = "h264";
constexpr const char* kHevc = "hevc";
constexpr int kPixFmtYuv420p = 0;
constexpr int kPixFmtYuvj420p = 12;
constexpr int kPixFmtNv12 = 23;
constexpr int kAverrorEagain = -11;

// Leading fields, unchanged since FFmpeg 4
struct AvPacketHead {
    void* buf;
    int64_t pts, dts;
    uint8_t* data;
    int size;
};
struct AvFrameHead {
    uint8_t* data[8];
    int linesize[8];
    uint8_t** extendedData;
    int width, height;
    int nbSamples;
    int format;
};

struct Api {
    std::string source;
    int i010Format = -1;
    int p010Format = -1;
    unsigned (*avcodec_version)() = nullptr;
    const void* (*avcodec_find_decoder_by_name)(const char*) = nullptr;
    void* (*avcodec_alloc_context3)(const void*) = nullptr;
    int (*avcodec_open2)(void*, const void*, void**) = nullptr;
    void (*avcodec_free_context)(void**) = nullptr;
    int (*avcodec_send_packet)(void*, const void*) = nullptr;
    int (*avcodec_receive_frame)(void*, void*) = nullptr;
    void* (*av_packet_alloc)() = nullptr;
    void (*av_packet_free)(void**) = nullptr;
    void* (*av_frame_alloc)() = nullptr;
    void* (*av_frame_clone)(const void*) = nullptr;
    void (*av_frame_free)(void**) = nullptr;
    void (*av_frame_unref)(void*) = nullptr;
    void (*av_buffer_unref)(void**) = nullptr;
    int (*av_opt_set)(void*, const char*, const char*, int) = nullptr;

    int64_t (*av_vesktop_decode_frame_pts)(const void*) = nullptr;
    int (*av_vesktop_hw_decode_profile)(const void*) = nullptr;
    int (*av_vesktop_hw_decode_supports)(const void*, const char*) = nullptr;
    int (*av_vesktop_hw_decode_open)(void*, const void*, const char*, const char*) = nullptr;
    int (*av_vesktop_hw_decode_create_device)(const char*, const char*, void**) = nullptr;
    int (*av_vesktop_hw_decode_attach_device)(void*, void*) = nullptr;
    int (*av_vesktop_hw_decode_receive)(void*, void*, void*) = nullptr;
    int (*av_vesktop_hw_decode_download)(void*, void*) = nullptr;

    int (*av_vesktop_hw_decode_receive_drm)(void*, void*, void*, int*, uint32_t*, uint64_t*, int*) = nullptr;

    using Resolver = std::function<void*(const char*)>;
    void LoadHardware(const Resolver& handle)
    {
        auto version = reinterpret_cast<unsigned (*)()>(handle("av_vesktop_hw_decode_version"));
        if (!version || version() != avcodec_version()) return;
        av_vesktop_decode_frame_pts =
            reinterpret_cast<decltype(av_vesktop_decode_frame_pts)>(handle("av_vesktop_decode_frame_pts"));
        av_vesktop_hw_decode_profile =
            reinterpret_cast<decltype(av_vesktop_hw_decode_profile)>(handle("av_vesktop_hw_decode_profile"));
        av_vesktop_hw_decode_supports =
            reinterpret_cast<decltype(av_vesktop_hw_decode_supports)>(handle("av_vesktop_hw_decode_supports"));
        av_vesktop_hw_decode_open =
            reinterpret_cast<decltype(av_vesktop_hw_decode_open)>(handle("av_vesktop_hw_decode_open"));
        av_vesktop_hw_decode_create_device =
            reinterpret_cast<decltype(av_vesktop_hw_decode_create_device)>(handle("av_vesktop_hw_decode_create_device"));
        av_vesktop_hw_decode_attach_device =
            reinterpret_cast<decltype(av_vesktop_hw_decode_attach_device)>(handle("av_vesktop_hw_decode_attach_device"));
        av_vesktop_hw_decode_receive =
            reinterpret_cast<decltype(av_vesktop_hw_decode_receive)>(handle("av_vesktop_hw_decode_receive"));
        av_vesktop_hw_decode_download =
            reinterpret_cast<decltype(av_vesktop_hw_decode_download)>(handle("av_vesktop_hw_decode_download"));
        av_vesktop_hw_decode_receive_drm =
            reinterpret_cast<decltype(av_vesktop_hw_decode_receive_drm)>(handle("av_vesktop_hw_decode_receive_drm"));
    }

    bool Load(const Resolver& handle, const Resolver& utilHandle)
    {
#define VV_SYM(name, h) name = reinterpret_cast<decltype(name)>(h(#name))
        VV_SYM(av_buffer_unref, utilHandle);
        VV_SYM(avcodec_version, handle);
        VV_SYM(avcodec_find_decoder_by_name, handle);
        VV_SYM(avcodec_alloc_context3, handle);
        VV_SYM(avcodec_open2, handle);
        VV_SYM(avcodec_free_context, handle);
        VV_SYM(avcodec_send_packet, handle);
        VV_SYM(avcodec_receive_frame, handle);
        VV_SYM(av_packet_alloc, handle);
        VV_SYM(av_packet_free, handle);
        VV_SYM(av_frame_alloc, utilHandle);
        VV_SYM(av_frame_clone, utilHandle);
        VV_SYM(av_frame_free, utilHandle);
        VV_SYM(av_frame_unref, utilHandle);
        VV_SYM(av_opt_set, utilHandle);

#undef VV_SYM
        if (auto pixFmt = reinterpret_cast<int (*)(const char*)>(utilHandle("av_get_pix_fmt"))) {
            i010Format = pixFmt("yuv420p10le");
            p010Format = pixFmt("p010le");
        }
        return avcodec_version && avcodec_find_decoder_by_name && avcodec_alloc_context3 && avcodec_open2 && avcodec_free_context &&
               avcodec_send_packet && avcodec_receive_frame && av_packet_alloc && av_packet_free && av_frame_alloc &&
               av_frame_free && av_frame_unref;
    }
    bool Has(const char* decoder) const { return avcodec_find_decoder_by_name && avcodec_find_decoder_by_name(decoder) != nullptr; }
};

// The host process first (Electron's libffmpeg), then system FFmpeg versions
const Api* ApiFor(const char* decoder)
{
    static std::vector<Api> apis = [] {
        std::vector<Api> list;
        auto log = [](const Api& a) {
            VV_LOGI("video", "ffmpeg %s (avcodec %u.%u): h264=%d h265=%d", a.source.c_str(), a.avcodec_version() >> 16,
                    (a.avcodec_version() >> 8) & 0xff, a.Has(kH264), a.Has(kHevc));
        };
        auto in = [](void* lib) { return [lib](const char* name) { return LibrarySymbol(lib, name); }; };
        // ours first (scripts/build-ffmpeg.sh, next to the module): H.264 and H.265 without the system's FFmpeg.
        // One library with -Bsymbolic, loaded without isolation (malloc / free stay the process')
        if (void* h = OpenLibrary({VV_LOCAL_LIBRARY("ffmpeg")}, false)) {
            Api a;
            a.source = "bundled " VV_LOCAL_LIBRARY("ffmpeg");
            if (a.Load(in(h), in(h))) {
                a.LoadHardware(in(h));
                log(a);
                list.push_back(a);
            }
        }
        auto covered = [&](const char* decoder) {
            for (auto& a : list)
                if (a.Has(decoder)) return true;
            return false;
        };
        // A versioned FFmpeg, the newest that loads, FFmpeg 9 … 4.4 (the struct prefixes above are the same in all).
        // Linux: the system's, only for what the host lacks (Electron's libffmpeg has H.264 but no HEVC). Windows: the
        // DLLs shipped next to the module (scripts/build-ffmpeg.ps1, never one from PATH), ours, so ahead of the host's
        auto versioned = [&] {
            for (int v : {63, 62, 61, 60, 59, 58}) {
                if (covered(kH264) && covered(kHevc)) break;
#ifdef _WIN32
                auto codec = "avcodec-" + std::to_string(v) + ".dll";
                void* h = OpenLocalLibrary(codec.c_str());
                auto utilName = "avutil-" + std::to_string(v - 2) + ".dll";
#else
                auto codec = "libavcodec.so." + std::to_string(v);
                void* h = OpenLibrary({codec.c_str()}, true);
                auto utilName = "libavutil.so." + std::to_string(v - 2);
#endif
                if (!h) continue;
                // libavutil is a dependency of libavcodec and already loaded with it (avutil major = avcodec major - 2)
                void* util = LoadedLibrary(utilName.c_str());
                Api a;
                a.source = codec;
                if (util && a.Load(in(h), in(util))) {
#ifdef _WIN32
                    if (void* shim = OpenLocalLibrary(VV_LOCAL_LIBRARY("hw_decode"))) a.LoadHardware(in(shim));
#endif
                    log(a);
                    list.push_back(a);
                    break;
                }
                CloseLibrary(h);
            }
        };
#ifdef _WIN32
        versioned();
#endif
        Api host;
#ifdef _WIN32
        // Electron's FFmpeg is its own DLL on Windows, next to the executable
        host.source = "host ffmpeg.dll";
        void* hostLib = LoadedLibrary("ffmpeg.dll");
        if (hostLib && host.Load(in(hostLib), in(hostLib))) {
#else
        host.source = "host libffmpeg";
        if (host.Load(HostSymbol, HostSymbol)) {
#endif
            log(host);
            list.push_back(host);
        }
#ifndef _WIN32
        versioned();
#endif
        if (!covered(kHevc)) VV_LOGI("video", "no FFmpeg with an HEVC decoder: H.265 is not offered");
        if (!covered(kH264)) VV_LOGW("video", "no FFmpeg with an H.264 decoder: H.264 is not offered");
        return list;
    }();
    for (auto& a : apis)
        if (a.Has(decoder)) return &a;
    return nullptr;
}

const char* DecoderName(FfmpegCodec codec)
{
    return codec == FfmpegCodec::H264 ? kH264 : kHevc;
}

struct BackendStats {
    const char* name;
    std::atomic<uint64_t> initialized{0};
    std::atomic<uint64_t> processed{0};
    std::atomic<uint64_t> dmaBufExportProbes{0};
    std::atomic<uint64_t> dmaBufExports{0};
    std::atomic<unsigned> readbackFormats{0};
    mutable std::mutex modesMutex;
    std::deque<FfmpegDecodeMode> modes;

    void ObserveMode(const FfmpegDecodeMode& mode)
    {
        std::lock_guard lock(modesMutex);
        auto existing = std::find(modes.begin(), modes.end(), mode);
        if (existing != modes.end()) modes.erase(existing);
        // A remote sender can change coded dimensions repeatedly.
        if (modes.size() == 32) modes.pop_front();
        modes.push_back(mode);
    }
};

constexpr const char* kReadbackFormatNames[] = {"nv12", "p010le", "yuv420p10le", "yuv420p", "yuvj420p"};

auto& DecodeBackendStats(FfmpegCodec codec)
{
#ifdef _WIN32
    static BackendStats stats[2][2] = {{{"d3d11va"}, {"cuda"}}, {{"d3d11va"}, {"cuda"}}};
#else
    static BackendStats stats[2][2] = {{{"cuda"}, {"vaapi"}}, {{"cuda"}, {"vaapi"}}};
#endif
    return stats[codec == FfmpegCodec::H264 ? 0 : 1];
}

// The downloaded NV12 frame owns CPU planes through FFmpeg's buffer refs.
class FfmpegNv12Buffer : public webrtc::NV12BufferInterface {
public:
    FfmpegNv12Buffer(std::shared_ptr<const AvFrameHead> frame) : frame_(std::move(frame)) {}
    int width() const override { return frame_->width; }
    int height() const override { return frame_->height; }
    int StrideY() const override { return frame_->linesize[0]; }
    int StrideUV() const override { return frame_->linesize[1]; }
    const uint8_t* DataY() const override { return frame_->data[0]; }
    const uint8_t* DataUV() const override { return frame_->data[1]; }

    webrtc::scoped_refptr<webrtc::I420BufferInterface> ToI420() override
    {
        auto converted = webrtc::I420Buffer::Create(width(), height());
        if (libyuv::NV12ToI420(DataY(), StrideY(), DataUV(), StrideUV(), converted->MutableDataY(),
                              converted->StrideY(), converted->MutableDataU(), converted->StrideU(),
                              converted->MutableDataV(), converted->StrideV(), width(), height()) != 0)
            return nullptr;
        return converted;
    }

private:
    std::shared_ptr<const AvFrameHead> frame_;
};

class DecodeDevicePool {
public:
    int Acquire(const Api* api, const char* backend, const char* device, std::shared_ptr<void>& output)
    {
        std::lock_guard lock(mutex_);
        std::erase_if(devices_, [](const auto& entry) { return entry.second.expired(); });
        const auto key = std::tuple(api, std::string(backend), std::string(device ? device : ""));
        if (auto it = devices_.find(key); it != devices_.end()) {
            output = it->second.lock();
            if (output) {
                VV_LOGI("video", "decoder device pool: reused %s on %s", backend, device ? device : "default device");
                return 0;
            }
        }
        void* context = nullptr;
        int rc = api->av_vesktop_hw_decode_create_device(backend, device, &context);
        if (rc < 0) return rc;
        output = std::shared_ptr<void>(context, [unref = api->av_buffer_unref](void* ref) { unref(&ref); });
        devices_[key] = output;
        VV_LOGI("video", "decoder device pool: created %s on %s", backend, device ? device : "default device");
        return 0;
    }

    void Forget(const std::shared_ptr<void>& device)
    {
        if (!device) return;
        std::lock_guard lock(mutex_);
        if (std::erase_if(devices_, [&device](const auto& entry) { return entry.second.lock() == device; }))
            VV_LOGI("video", "decoder device pool: removed context after device I/O error");
    }

private:
    std::mutex mutex_;
    std::map<std::tuple<const Api*, std::string, std::string>, std::weak_ptr<void>> devices_;
};

DecodeDevicePool& DevicePool()
{
    static DecodeDevicePool pool;
    return pool;
}

class FfmpegDecoder : public webrtc::VideoDecoder {
public:
    FfmpegDecoder(const Api* api, FfmpegCodec codec, const VideoDecoderPreference& preference)
        : api_(api), codec_(codec), preference_(preference) {}
    ~FfmpegDecoder() override { Release(); }

    bool Configure(const Settings&) override
    {
        Release();
        const char* timing = std::getenv("VESKTOP_MEDIA_DECODER_TIMING");
        measureTiming_ = timing && std::strcmp(timing, "1") == 0;
        const char* preference = preference_.backend.empty()
            ? std::getenv("VESKTOP_MEDIA_DECODER") : preference_.backend.c_str();
        const bool hasHardware = api_->av_vesktop_hw_decode_open && api_->av_vesktop_hw_decode_receive;
        if (hasHardware && preference) {
            if (std::strcmp(preference, "hardware") == 0 && OpenHardware()) return true;
            const char* device = PreferredDevice();
            if (device && !*device) device = nullptr;
            if (std::strcmp(preference, "cuda") == 0 && Open("cuda", device)) return true;
#ifdef _WIN32
            if (std::strcmp(preference, "d3d11va") == 0 && Open("d3d11va", device)) return true;
#else
            if (std::strcmp(preference, "vaapi") == 0 && Open("vaapi", device ? device : VaapiDevice())) return true;
#endif
        }
        if (!Open(nullptr, nullptr)) return false;
        tryHardwareAtKeyframe_ = hasHardware && (!preference || std::strcmp(preference, "auto") == 0);
        return true;
    }

    int32_t Decode(const webrtc::EncodedImage& input, int64_t) override
    {
        if (!ctx_ || !callback_) return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
        if (!input.data() || input.size() == 0 || input.size() > std::numeric_limits<int>::max()) return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
        if (needsKeyframe_ && !input.IsKey()) return WEBRTC_VIDEO_CODEC_ERROR;
        // The software I420 path uses less CPU than GPU readback on small
        // streams and at up to 720p/30 fps in our measurements. Reevaluate
        // those cases at keyframes and attempt hardware once on a larger load.
        if (tryHardwareAtKeyframe_) {
            const uint32_t timestamp = input.RtpTimestamp();
            const uint32_t interval = lastAutoTimestamp_ ? timestamp - *lastAutoTimestamp_ : 0;
            lastAutoTimestamp_ = timestamp;
            // A single timestamp jump at a keyframe does not establish a sustained high frame rate.
            constexpr uint32_t kFastFrameInterval = 2850;
            constexpr unsigned kFastIntervalsNeeded = 3;
            fastIntervals_ = interval > 0 && interval < kFastFrameInterval
                ? std::min(fastIntervals_ + 1, kFastIntervalsNeeded) : 0;
            if (input.IsKey() && ShouldTryHardware(input, fastIntervals_ == kFastIntervalsNeeded)) {
                Release();
                if (!OpenHardware() && !Open(nullptr, nullptr)) return WEBRTC_VIDEO_CODEC_ERROR;
            }
        }
        needsKeyframe_ = false;
        // FFmpeg wants zeroed padding after the data
        buffer_.assign(input.data(), input.data() + input.size());
        buffer_.resize(input.size() + 64, 0);
        auto* pkt = static_cast<AvPacketHead*>(packet_);
        pkt->pts = input.RtpTimestamp();
        pkt->data = buffer_.data();
        pkt->size = static_cast<int>(input.size());
        const auto sendStart = measureTiming_ ? Clock::now() : Clock::time_point{};
        int rc = api_->avcodec_send_packet(ctx_, packet_);
        if (measureTiming_) {
            timing_.send += Clock::now() - sendStart;
            ++timing_.sendCalls;
        }
        pkt->data = nullptr;
        pkt->size = 0;
        if (rc < 0 && rc != kAverrorEagain) {
            if (errors_++ < 5) VV_LOGW("video", "ffmpeg: decoding a %zu byte frame failed (%d)", input.size(), rc);
            return Recover(input, true, rc);
        }

        // The frame's quantizer, for the receive stats (qp_sum): how much detail the sender's encoder kept
        std::optional<uint8_t> qp;
        if (codec_ == FfmpegCodec::H264) {
            h264Parser_.ParseBitstream({input.data(), input.size()});
            if (auto q = h264Parser_.GetLastSliceQp(); q && *q >= 0 && *q <= 51) qp = static_cast<uint8_t>(*q);
        } else {
            h265Parser_.ParseBitstream({input.data(), input.size()});
            if (auto q = h265Parser_.GetLastSliceQp(); q && *q >= 0 && *q <= 51) qp = static_cast<uint8_t>(*q);
        }

        FrameMetadata inputMetadata{input.RtpTimestamp(),
                                    input.ColorSpace() ? std::optional(*input.ColorSpace()) : std::nullopt, qp};
        if (rc == 0 && api_->av_vesktop_decode_frame_pts) {
            if (pending_.size() == 64) pending_.pop_front();
            pending_.push_back(inputMetadata);
        }

        bool got = false;
        int receive;
        for (;;) {
            const auto receiveStart = measureTiming_ ? Clock::now() : Clock::time_point{};
            receive = Receive();
            const auto wrapStart = measureTiming_ ? Clock::now() : Clock::time_point{};
            if (measureTiming_) {
                timing_.receive += wrapStart - receiveStart;
                ++timing_.receiveCalls;
            }
            if (receive != 0) break;
            auto* f = static_cast<AvFrameHead*>(frame_);
            auto pixels = WrapDecodedFrame(*f);
            if (measureTiming_) {
                timing_.wrap += Clock::now() - wrapStart;
                ++timing_.wrapCalls;
            }
            if (pixels) {
                lastDecodedPixels_ = static_cast<int64_t>(f->width) * f->height;
                if (stats_) {
                    const int formats[] = {kPixFmtNv12, api_->p010Format, api_->i010Format,
                                           kPixFmtYuv420p, kPixFmtYuvj420p};
                    for (unsigned i = 0; i < std::size(formats); ++i) {
                        if (formats[i] < 0 || formats[i] != f->format) continue;
                        const unsigned bit = 1u << i;
                        if (!(stats_->readbackFormats.load(std::memory_order_relaxed) & bit))
                            stats_->readbackFormats.fetch_or(bit, std::memory_order_relaxed);
                        const int profile = api_->av_vesktop_hw_decode_profile
                            ? api_->av_vesktop_hw_decode_profile(ctx_) : -99;
                        const FfmpegDecodeMode mode{profile, f->width, f->height, i};
                        if (mode != lastObservedMode_) {
                            stats_->ObserveMode(mode);
                            lastObservedMode_ = mode;
                        }
                        break;
                    }
                }
                if (surface_ && !gotHardwareFrame_) {
                    VV_LOGI("video", "decoder %s/%s: first GPU frame downloaded (%dx%d, format %d)",
                            DecoderName(codec_), hardware_, f->width, f->height, f->format);
                    gotHardwareFrame_ = true;
                    if (stats_) stats_->processed.fetch_add(1, std::memory_order_relaxed);
                }
                auto metadata = inputMetadata;
                if (api_->av_vesktop_decode_frame_pts) {
                    int64_t pts = api_->av_vesktop_decode_frame_pts(frame_);
                    auto it = std::find_if(pending_.begin(), pending_.end(),
                                           [pts](const FrameMetadata& m) { return m.rtp == pts; });
                    if (it != pending_.end()) {
                        metadata = *it;
                        pending_.erase(it);
                    }
                }
                auto frame = webrtc::VideoFrame::Builder()
                                 .set_video_frame_buffer(pixels)
                                 .set_rtp_timestamp(metadata.rtp)
                                 .set_color_space(metadata.colorSpace)
                                 .build();
                callback_->Decoded(frame, std::nullopt, metadata.qp);
                got = true;
            } else if (!warnedFormat_) {
                warnedFormat_ = true;
                VV_LOGW("video", "unsupported decoded pixel format %d", f->format);
            }
            api_->av_frame_unref(frame_);
            if (!pixels) return Recover(input, !got);
        }
        if (receive != kAverrorEagain) {
            if (errors_++ < 5) VV_LOGW("video", "decoder %s: receive failed (%d)", DecoderName(codec_), receive);
            return Recover(input, !got, receive);
        }
        return got || rc == 0 ? WEBRTC_VIDEO_CODEC_OK : WEBRTC_VIDEO_CODEC_ERROR;
    }

    int32_t RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback* callback) override
    {
        callback_ = callback;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t Release() override
    {
        if (timing_.sendCalls) {
            using std::chrono::duration_cast;
            using std::chrono::microseconds;
            VV_LOGI("video",
                    "decoder timing %s/%s: send=%lldus/%llu calls receive=%lldus/%llu calls wrap=%lldus/%llu calls readback=%lldus/%llu calls",
                    DecoderName(codec_), hardware_ ? hardware_ : "software",
                    static_cast<long long>(duration_cast<microseconds>(timing_.send).count()),
                    static_cast<unsigned long long>(timing_.sendCalls),
                    static_cast<long long>(duration_cast<microseconds>(timing_.receive).count()),
                    static_cast<unsigned long long>(timing_.receiveCalls),
                    static_cast<long long>(duration_cast<microseconds>(timing_.wrap).count()),
                    static_cast<unsigned long long>(timing_.wrapCalls),
                    static_cast<long long>(duration_cast<microseconds>(timing_.readback).count()),
                    static_cast<unsigned long long>(timing_.readbackCalls));
            timing_ = {};
        }
        if (ctx_) api_->avcodec_free_context(&ctx_);
        if (packet_) api_->av_packet_free(&packet_);
        if (frame_) api_->av_frame_free(&frame_);
        if (surface_) api_->av_frame_free(&surface_);
        deviceContext_.reset();
        hardware_ = nullptr;
        stats_ = nullptr;
        lastObservedMode_.reset();
        probeDmaBuf_ = false;
        needsKeyframe_ = false;
        tryHardwareAtKeyframe_ = false;
        lastAutoTimestamp_.reset();
        fastIntervals_ = 0;
        lastDecodedPixels_ = 0;
        gotHardwareFrame_ = false;
        pending_.clear();
        return WEBRTC_VIDEO_CODEC_OK;
    }

    DecoderInfo GetDecoderInfo() const override
    {
        DecoderInfo info;
        info.implementation_name = hardware_ ? std::string("FFmpeg ") + hardware_ : "FFmpeg";
        info.is_hardware_accelerated = hardware_ != nullptr;
        return info;
    }

private:
    using Clock = std::chrono::steady_clock;
    struct Timing {
        Clock::duration send{};
        Clock::duration receive{};
        Clock::duration wrap{};
        Clock::duration readback{};
        uint64_t sendCalls = 0;
        uint64_t receiveCalls = 0;
        uint64_t wrapCalls = 0;
        uint64_t readbackCalls = 0;
    };

    bool ShouldTryHardware(const webrtc::EncodedImage& input, bool sustainedHighRate) const
    {
        const int64_t encodedPixels = static_cast<int64_t>(input._encodedWidth) * input._encodedHeight;
        const int64_t pixels = encodedPixels > 0 ? encodedPixels : lastDecodedPixels_;
        if (pixels > 1280 * 720) return true;
        return pixels > 320 * 240 && sustainedHighRate;
    }

    int Receive()
    {
        if (!surface_) return api_->avcodec_receive_frame(ctx_, frame_);
        if (!probeDmaBuf_) {
            // Keep receive totals comparable with older logs. Readback is a subset
            // measured separately when the bundled shim exposes the split path.
            if (!measureTiming_ || !api_->av_vesktop_hw_decode_download)
                return api_->av_vesktop_hw_decode_receive(ctx_, frame_, surface_);
            const int rc = api_->avcodec_receive_frame(ctx_, surface_);
            if (rc < 0) return rc;
            const auto start = Clock::now();
            const int result = api_->av_vesktop_hw_decode_download(frame_, surface_);
            timing_.readback += Clock::now() - start;
            ++timing_.readbackCalls;
            return result;
        }
        constexpr int kNotProbed = std::numeric_limits<int>::min();
        int status = kNotProbed, planes = 0;
        uint32_t fourcc = 0;
        uint64_t modifier = 0;
        int rc = api_->av_vesktop_hw_decode_receive_drm(ctx_, frame_, surface_, &status, &fourcc, &modifier, &planes);
        if (status != kNotProbed) {
            probeDmaBuf_ = false;
            if (stats_) {
                stats_->dmaBufExportProbes.fetch_add(1, std::memory_order_relaxed);
                if (status >= 0) stats_->dmaBufExports.fetch_add(1, std::memory_order_relaxed);
            }
            if (status < 0)
                VV_LOGI("video", "decoder %s/%s: direct DMA-BUF export unavailable (%d)", DecoderName(codec_), hardware_, status);
            else
                VV_LOGI("video", "decoder %s/%s: direct DMA-BUF export validated (first layer fourcc 0x%x, first object modifier 0x%llx, %d planes)",
                        DecoderName(codec_), hardware_, fourcc, static_cast<unsigned long long>(modifier), planes);
        }
        return rc;
    }

    struct FrameMetadata {
        uint32_t rtp;
        std::optional<webrtc::ColorSpace> colorSpace;
        std::optional<uint8_t> qp;
    };

    webrtc::scoped_refptr<webrtc::VideoFrameBuffer> WrapDecodedFrame(const AvFrameHead& frame)
    {
        if (frame.width <= 0 || frame.height <= 0) return nullptr;
        if (frame.format == kPixFmtYuv420p || frame.format == kPixFmtYuvj420p) return WrapOrCopyI420(frame);
        if (frame.format == kPixFmtNv12) {
            const int64_t chromaRow = 2 * ((static_cast<int64_t>(frame.width) + 1) / 2);
            if (!frame.data[0] || !frame.data[1] || frame.linesize[0] < frame.width || frame.linesize[1] < chromaRow)
                return nullptr;
            if (api_->av_frame_clone) {
                if (auto* clone = static_cast<AvFrameHead*>(api_->av_frame_clone(frame_))) {
                    std::shared_ptr<const AvFrameHead> owner(clone, [freeFrame = api_->av_frame_free](AvFrameHead* p) {
                        void* frame = p;
                        freeFrame(&frame);
                    });
                    return webrtc::make_ref_counted<FfmpegNv12Buffer>(std::move(owner));
                }
            }
            auto converted = webrtc::I420Buffer::Create(frame.width, frame.height);
            if (libyuv::NV12ToI420(frame.data[0], frame.linesize[0], frame.data[1], frame.linesize[1],
                                  converted->MutableDataY(), converted->StrideY(), converted->MutableDataU(),
                                  converted->StrideU(), converted->MutableDataV(), converted->StrideV(),
                                  frame.width, frame.height) == 0)
                return converted;
            return nullptr;
        }
        if (frame.format >= 0 && (frame.format == api_->i010Format || frame.format == api_->p010Format))
            return Convert10Bit(frame);
        return nullptr;
    }

    webrtc::scoped_refptr<webrtc::I420BufferInterface> WrapOrCopyI420(const AvFrameHead& frame)
    {
        const int cw = frame.width / 2 + frame.width % 2;
        if (api_->av_frame_clone && frame.linesize[0] >= frame.width &&
            frame.linesize[1] >= cw && frame.linesize[2] >= cw) {
            if (auto* clone = static_cast<AvFrameHead*>(api_->av_frame_clone(frame_))) {
                // FFmpeg may copy a non-reference-counted source during clone, so use the clone's planes.
                std::shared_ptr<void> owner(clone, [freeFrame = api_->av_frame_free](void* p) { freeFrame(&p); });
                return webrtc::WrapI420Buffer(clone->width, clone->height, clone->data[0], clone->linesize[0],
                                               clone->data[1], clone->linesize[1], clone->data[2], clone->linesize[2],
                                               [owner = std::move(owner)] {});
            }
        }
        return webrtc::I420Buffer::Copy(frame.width, frame.height, frame.data[0], frame.linesize[0], frame.data[1],
                                        frame.linesize[1], frame.data[2], frame.linesize[2]);
    }

    webrtc::scoped_refptr<webrtc::I420BufferInterface> Convert10Bit(const AvFrameHead& frame)
    {
        auto* y = reinterpret_cast<const uint16_t*>(frame.data[0]);
        auto* u = reinterpret_cast<const uint16_t*>(frame.data[1]);
        int yStride = frame.linesize[0] / 2;
        int uStride = frame.linesize[1] / 2;
        const bool p010 = frame.format == api_->p010Format;
        const int cw = frame.width / 2 + frame.width % 2;
        if (!y || !u || frame.linesize[0] % 2 || frame.linesize[1] % 2 || yStride < frame.width ||
            uStride < static_cast<int64_t>(cw) * (p010 ? 2 : 1))
            return nullptr;
        if (!p010 && (!frame.data[2] || frame.linesize[2] % 2 || frame.linesize[2] / 2 < cw))
            return nullptr;

        auto i420 = webrtc::I420Buffer::Create(frame.width, frame.height);
        if (p010) {
            if (libyuv::P010ToI420(y, yStride, u, uStride, i420->MutableDataY(), i420->StrideY(),
                                  i420->MutableDataU(), i420->StrideU(), i420->MutableDataV(), i420->StrideV(),
                                  frame.width, frame.height) != 0)
                return nullptr;
            return i420;
        }
        auto* v = reinterpret_cast<const uint16_t*>(frame.data[2]);
        if (libyuv::I010ToI420(y, yStride, u, uStride, v, frame.linesize[2] / 2, i420->MutableDataY(), i420->StrideY(),
                              i420->MutableDataU(), i420->StrideU(), i420->MutableDataV(), i420->StrideV(),
                              frame.width, frame.height) != 0)
            return nullptr;
        return i420;
    }

#ifndef _WIN32
    static const char* VaapiDevice()
    {
        const char* device = std::getenv("VESKTOP_MEDIA_VAAPI_DEVICE");
        return device && *device ? device : nullptr;
    }
#endif

    const char* PreferredDevice() const
    {
        if (!preference_.device.empty()) return preference_.device.c_str();
        return preference_.backend.empty() ? std::getenv("VESKTOP_MEDIA_DECODER_DEVICE") : nullptr;
    }

    bool OpenHardware()
    {
#ifdef _WIN32
        return Open("d3d11va", nullptr) || Open("cuda", nullptr);
#else
        // An explicit device constrains hardware selection. Falling back to an
        // unrelated GPU could silently introduce a cross-device copy.
        if (const char* device = PreferredDevice(); device && *device) {
            if (*device == '/') return Open("vaapi", device);
            unsigned int ordinal;
            const auto* end = device + std::strlen(device);
            const auto parsed = std::from_chars(device, end, ordinal);
            if (parsed.ec != std::errc{} || parsed.ptr != end ||
                ordinal > static_cast<unsigned int>(std::numeric_limits<int>::max())) {
                VV_LOGW("video", "decoder %s: invalid CUDA device ordinal %s", DecoderName(codec_), device);
                return false;
            }
            return Open("cuda", std::to_string(ordinal).c_str());
        }
        return Open("cuda", nullptr) || Open("vaapi", VaapiDevice());
#endif
    }

    int OpenDevice(const void* decoder, const char* hardware, const char* device)
    {
        if (!api_->av_vesktop_hw_decode_create_device || !api_->av_vesktop_hw_decode_attach_device ||
            !api_->av_vesktop_hw_decode_supports || !api_->av_buffer_unref)
            return api_->av_vesktop_hw_decode_open(ctx_, decoder, hardware, device);
        if (!api_->av_vesktop_hw_decode_supports(decoder, hardware))
            return api_->av_vesktop_hw_decode_open(ctx_, decoder, hardware, device);
        int rc = DevicePool().Acquire(api_, hardware, device, deviceContext_);
        return rc < 0 ? rc : api_->av_vesktop_hw_decode_attach_device(ctx_, deviceContext_.get());
    }

    bool Open(const char* hardware, const char* device)
    {
        const void* decoder = api_->avcodec_find_decoder_by_name(DecoderName(codec_));
        ctx_ = api_->avcodec_alloc_context3(decoder);
        if (!ctx_) return false;
        if (api_->av_opt_set) {
            api_->av_opt_set(ctx_, "threads", hardware ? "1" : "auto", 1);
            api_->av_opt_set(ctx_, "thread_type", "slice", 1);
            api_->av_opt_set(ctx_, "flags", "+low_delay", 1);
        }
        if (hardware) {
            int rc = OpenDevice(decoder, hardware, device);
            if (rc < 0) {
                VV_LOGI("video", "decoder %s/%s: device %s unavailable (%d)", DecoderName(codec_), hardware,
                        device ? device : "default", rc);
                Release();
                return false;
            }
        }
        int rc = api_->avcodec_open2(ctx_, decoder, nullptr);
        if (rc < 0) {
            VV_LOGW("video", "decoder %s/%s: cannot open (%d)", DecoderName(codec_),
                    hardware ? hardware : "software", rc);
            Release();
            return false;
        }
        packet_ = api_->av_packet_alloc();
        frame_ = api_->av_frame_alloc();
        if (hardware) surface_ = api_->av_frame_alloc();
        if (!packet_ || !frame_ || (hardware && !surface_)) {
            Release();
            return false;
        }
        hardware_ = hardware;
        const char* probe = std::getenv("VESKTOP_MEDIA_PROBE_DMABUF");
        probeDmaBuf_ = hardware && api_->av_vesktop_hw_decode_receive_drm && probe && std::strcmp(probe, "1") == 0;
        if (hardware) {
            for (auto& candidate : DecodeBackendStats(codec_)) {
                if (std::strcmp(hardware, candidate.name) == 0) {
                    stats_ = &candidate;
                    candidate.initialized.fetch_add(1, std::memory_order_relaxed);
                    break;
                }
            }
            VV_LOGI("video", "decoder %s/%s: initialized hybrid pipeline on %s", DecoderName(codec_), hardware,
                    device ? device : "default device");
        }
        return true;
    }

    int32_t Recover(const webrtc::EncodedImage& input, bool retry, int error = 0)
    {
        if (!hardware_) return WEBRTC_VIDEO_CODEC_ERROR;
        VV_LOGW("video", "decoder fallback: %s/%s -> software", DecoderName(codec_), hardware_);
        // Existing streams keep their reference. After device I/O fails,
        // a new stream must open a fresh context.
        if (error == -EIO || error == -ENODEV) DevicePool().Forget(deviceContext_);
        Release();
        if (!Open(nullptr, nullptr)) return WEBRTC_VIDEO_CODEC_ERROR;
        needsKeyframe_ = true;
        if (retry && input.IsKey()) return Decode(input, 0);
        return WEBRTC_VIDEO_CODEC_ERROR;
    }

    const Api* api_;
    FfmpegCodec codec_;
    const VideoDecoderPreference preference_;
    void* ctx_ = nullptr;
    std::shared_ptr<void> deviceContext_;
    void* packet_ = nullptr;
    void* frame_ = nullptr;
    void* surface_ = nullptr;
    const char* hardware_ = nullptr;
    BackendStats* stats_ = nullptr;
    std::optional<FfmpegDecodeMode> lastObservedMode_;
    Timing timing_;
    bool measureTiming_ = false;
    bool probeDmaBuf_ = false;
    bool needsKeyframe_ = false;
    bool tryHardwareAtKeyframe_ = false;
    std::optional<uint32_t> lastAutoTimestamp_;
    unsigned fastIntervals_ = 0;
    int64_t lastDecodedPixels_ = 0;
    bool gotHardwareFrame_ = false;
    std::vector<uint8_t> buffer_;
    std::deque<FrameMetadata> pending_;
    webrtc::H264BitstreamParser h264Parser_;
    webrtc::H265BitstreamParser h265Parser_;
    webrtc::DecodedImageCallback* callback_ = nullptr;
    bool warnedFormat_ = false;
    int errors_ = 0;
};

} // namespace

const char* FfmpegReadbackFormatName(unsigned index)
{
    return kReadbackFormatNames[index];
}

unsigned FfmpegReadbackBitDepth(unsigned index)
{
    return index == 1 || index == 2 ? 10 : 8;
}

bool FfmpegCanDecode(FfmpegCodec codec)
{
    return ApiFor(DecoderName(codec)) != nullptr;
}

std::vector<FfmpegDecodeBackend> FfmpegDecodeBackends(FfmpegCodec codec)
{
    auto* api = ApiFor(DecoderName(codec));
    if (!api) return {};
    const void* decoder = api->avcodec_find_decoder_by_name(DecoderName(codec));
    std::vector<FfmpegDecodeBackend> result;
    for (const auto& backend : DecodeBackendStats(codec)) {
        std::vector<std::string> formats;
        const auto observed = backend.readbackFormats.load(std::memory_order_relaxed);
        for (unsigned i = 0; i < std::size(kReadbackFormatNames); ++i) {
            if (observed & (1u << i)) formats.emplace_back(kReadbackFormatNames[i]);
        }
        std::lock_guard lock(backend.modesMutex);
        result.push_back({backend.name, api->av_vesktop_hw_decode_supports &&
                                           api->av_vesktop_hw_decode_supports(decoder, backend.name) != 0,
                          backend.initialized.load(std::memory_order_relaxed),
                          backend.processed.load(std::memory_order_relaxed),
                          backend.dmaBufExportProbes.load(std::memory_order_relaxed),
                          backend.dmaBufExports.load(std::memory_order_relaxed),
                          std::move(formats),
                          {backend.modes.begin(), backend.modes.end()}});
    }
    return result;
}

std::unique_ptr<webrtc::VideoDecoder> CreateFfmpegDecoder(FfmpegCodec codec, const VideoDecoderPreference& preference)
{
    auto* api = ApiFor(DecoderName(codec));
    if (!api) return nullptr;
    return std::make_unique<FfmpegDecoder>(api, codec, preference);
}

} // namespace vv
