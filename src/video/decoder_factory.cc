#include "video/decoder_factory.h"

#include <api/video_codecs/sdp_video_format.h>
#include <modules/video_coding/codecs/av1/dav1d_decoder.h>
#include <modules/video_coding/codecs/vp8/include/vp8.h>
#include <modules/video_coding/codecs/vp9/include/vp9.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string_view>

#ifdef __linux__
#include <drm.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>

#include "capture/egl_dmabuf.h"
#include <optional>
#elif defined(_WIN32)
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include "common/platform.h"
#endif

#include "video/ffmpeg.h"
#include "video/ffmpeg_encoder.h"

namespace vv {

std::string WebrtcCodecName(const std::string& name)
{
    if (name == "AV1X" || name == "AV1") return "AV1";
    if (name == "VP8" || name == "VP9" || name == "H264" || name == "H265") return name;
    return "";
}

std::vector<webrtc::SdpVideoFormat> DecoderFactory::GetSupportedFormats() const
{
    std::vector<webrtc::SdpVideoFormat> formats = {webrtc::SdpVideoFormat("VP8"), webrtc::SdpVideoFormat("VP9"),
                                                   webrtc::SdpVideoFormat("AV1")};
    if (FfmpegCanDecode(FfmpegCodec::H264)) formats.emplace_back("H264");
    if (FfmpegCanDecode(FfmpegCodec::H265)) formats.emplace_back("H265");
    return formats;
}

std::unique_ptr<webrtc::VideoDecoder> DecoderFactory::Create(const webrtc::Environment& env, const webrtc::SdpVideoFormat& format)
{
    const auto& n = format.name;
    if (n == "VP8") return webrtc::CreateVp8Decoder(env);
    if (n == "VP9") return webrtc::VP9Decoder::Create();
    if (n == "AV1") return webrtc::CreateDav1dDecoder(env);
    if (n == "H264") return CreateFfmpegDecoder(FfmpegCodec::H264, preference_);
    if (n == "H265") return CreateFfmpegDecoder(FfmpegCodec::H265, preference_);
    return nullptr;
}

json CodecCapabilities()
{
    // Opt-in test negotiation mask for matched H.264 Discord A/B runs.
    const char* onlyH264 = std::getenv("VESKTOP_MEDIA_TEST_ADVERTISE_H264_ONLY");
    const bool restrictEncode = onlyH264 && std::string_view(onlyH264) == "1";
    // VP8 always (libvpx); H.264 / H.265 when an FFmpeg encoder really opens here (NVENC or the CPU)
    return json::array({
        {{"codec", "AV1"}, {"decode", true}, {"encode", false}},
        {{"codec", "H264"}, {"decode", FfmpegCanDecode(FfmpegCodec::H264)}, {"encode", FfmpegCanEncode(EncodeCodec::H264)}},
        {{"codec", "H265"}, {"decode", FfmpegCanDecode(FfmpegCodec::H265)}, {"encode", !restrictEncode && FfmpegCanEncode(EncodeCodec::H265)}},
        {{"codec", "VP8"}, {"decode", true}, {"encode", !restrictEncode}},
        {{"codec", "VP9"}, {"decode", true}, {"encode", false}},
    });
}

#ifdef __linux__
namespace {

json DrmCapabilities(const std::string& node)
{
    int fd = open(node.c_str(), O_RDWR | O_CLOEXEC);
    auto query = [fd](uint64_t capability) -> std::optional<uint64_t> {
        if (fd < 0) return std::nullopt;
        drm_get_cap cap{capability, 0};
        int rc;
        do rc = ioctl(fd, DRM_IOCTL_GET_CAP, &cap);
        while (rc < 0 && errno == EINTR);
        if (rc < 0) return std::nullopt;
        return cap.value;
    };
    const auto prime = query(DRM_CAP_PRIME);
    const auto syncObj = query(DRM_CAP_SYNCOBJ);
    const auto timeline = query(DRM_CAP_SYNCOBJ_TIMELINE);
    if (fd >= 0) close(fd);

    auto flag = [](std::optional<uint64_t> value, uint64_t mask) -> json {
        if (!value) return nullptr;
        return (*value & mask) != 0;
    };
    return {{"renderNodeOpened", fd >= 0},
            {"primeImportDeclared", flag(prime, DRM_PRIME_CAP_IMPORT)},
            {"primeExportDeclared", flag(prime, DRM_PRIME_CAP_EXPORT)},
            {"syncObjDeclared", flag(syncObj, 1)},
            {"syncObjTimelineDeclared", flag(timeline, 1)}};
}

} // namespace
#elif defined(_WIN32)
namespace {

json DxgiAdapters()
{
    using Microsoft::WRL::ComPtr;
    json adapters = json::array();
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) return adapters;

    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(index, adapter.GetAddressOf()))) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) continue;

        const bool software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        json profiles = json::array(), initialization = nullptr, videoInterface = nullptr;
        if (!software) {
            ComPtr<ID3D11Device> device;
            HRESULT result = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                device.GetAddressOf(), nullptr, nullptr);
            initialization = static_cast<int32_t>(result);
            if (SUCCEEDED(result)) {
                ComPtr<ID3D11VideoDevice> video;
                result = device.As(&video);
                videoInterface = static_cast<int32_t>(result);
                if (SUCCEEDED(result)) {
                    for (UINT i = 0, count = video->GetVideoDecoderProfileCount(); i < count; ++i) {
                        GUID profile{};
                        if (FAILED(video->GetVideoDecoderProfile(i, &profile))) continue;
                        wchar_t name[39];
                        if (!StringFromGUID2(profile, name, 39)) continue;
                        auto format = [&](DXGI_FORMAT pixelFormat) -> json {
                            BOOL supported = FALSE;
                            if (FAILED(video->CheckVideoDecoderFormat(&profile, pixelFormat, &supported))) return nullptr;
                            return supported != FALSE;
                        };
                        profiles.push_back({{"guid", Narrow(name)}, {"nv12Declared", format(DXGI_FORMAT_NV12)},
                                            {"p010Declared", format(DXGI_FORMAT_P010)}});
                    }
                }
            }
        }
        adapters.push_back({{"index", index}, {"name", Narrow(desc.Description)}, {"vendorId", desc.VendorId},
                           {"deviceId", desc.DeviceId}, {"luidHigh", desc.AdapterLuid.HighPart},
                           {"luidLow", desc.AdapterLuid.LowPart}, {"software", software},
                           {"videoDeviceResult", std::move(initialization)}, {"videoInterfaceResult", std::move(videoInterface)},
                           {"decoderProfiles", std::move(profiles)}});
    }
    return adapters;
}

} // namespace
#endif

json VideoPipelineCapabilities()
{
    json devices = json::array(), eglModes = json::array(), dxgiAdapters = json::array();
#if defined(__linux__)
    // Render nodes alone do not prove that an encoder or decoder can use the GPU.
    namespace fs = std::filesystem;
    auto read = [](const fs::path& path) {
        std::ifstream file(path);
        std::string value;
        std::getline(file, value);
        return value;
    };
    std::error_code iterationError;
    for (fs::directory_iterator it("/sys/class/drm", iterationError), end; !iterationError && it != end;
         it.increment(iterationError)) {
        std::string node = it->path().filename().string();
        if (node.rfind("renderD", 0) != 0) continue;
        auto devicePath = it->path() / "device";
        std::error_code error;
        auto driver = fs::read_symlink(devicePath / "driver", error).filename().string();
        const std::string renderNode = "/dev/dri/" + node;
        devices.push_back({{"renderNode", renderNode}, {"vendorId", read(devicePath / "vendor")},
                           {"deviceId", read(devicePath / "device")}, {"driver", driver},
                           {"driverVersion", read(devicePath / "driver/module/version")},
                           {"drmCapabilities", DrmCapabilities(renderNode)}});
    }
    for (const auto& mode : EglDmaBufModes()) {
        char modifier[19];
        std::snprintf(modifier, sizeof(modifier), "0x%016llx", static_cast<unsigned long long>(mode.modifier));
        eglModes.push_back({{"renderNode", mode.renderNode.empty() ? json(nullptr) : json(mode.renderNode)},
                            {"fourcc", mode.fourcc}, {"modifier", modifier}, {"frameRead", mode.frameRead},
                            {"externalOnly", mode.frameRead ? json(nullptr) : json(mode.externalOnly)}});
    }
#elif defined(_WIN32)
    dxgiAdapters = DxgiAdapters();
#endif
    json decoders = json::array(), encoders = json::array(), encoderModes = json::array();
    for (auto codec : {FfmpegCodec::H264, FfmpegCodec::H265}) {
        const char* name = codec == FfmpegCodec::H264 ? "H264" : "H265";
        for (auto& b : FfmpegDecodeBackends(codec)) {
            json modes = json::array();
            for (const auto& mode : b.observedModes) {
                modes.push_back({{"profileId", mode.profileId >= 0 ? json(mode.profileId) : json(nullptr)},
                                 {"width", mode.width}, {"height", mode.height},
                                 {"pixelFormat", FfmpegReadbackFormatName(mode.formatIndex)},
                                 {"bitDepth", FfmpegReadbackBitDepth(mode.formatIndex)}});
            }
            decoders.push_back({{"codec", name}, {"backend", b.name}, {"declared", b.declared},
                                {"sessionsInitialized", b.initialized}, {"sessionsWithFrame", b.processed},
                                {"observedReadbackFormats", std::move(b.readbackFormats)},
                                {"observedModes", std::move(modes)},
                                {"dmaBufExportProbes", b.dmaBufExportProbes}, {"dmaBufExports", b.dmaBufExports}});
        }
        const auto encodeCodec = codec == FfmpegCodec::H264 ? EncodeCodec::H264 : EncodeCodec::H265;
        for (const auto& mode : FfmpegObservedEncoderModes(encodeCodec))
            encoderModes.push_back({{"codec", name}, {"backend", mode.backend}, {"width", mode.width},
                                    {"height", mode.height}, {"configuredFps", mode.configuredFps}, {"inputFormat", "i420"}});
        for (auto& b : FfmpegWorkingEncoders(encodeCodec))
            encoders.push_back({{"codec", name}, {"backend", b.name}, {"family", b.family},
                                {"probeWidth", 256}, {"probeHeight", 144}});
    }
    return {{"drmDevices", std::move(devices)}, {"dxgiAdapters", std::move(dxgiAdapters)}, {"eglCaptureModes", std::move(eglModes)}, {"codecs", CodecCapabilities()},
            {"decoderBackends", std::move(decoders)}, {"encoderProbes", std::move(encoders)},
            {"observedEncoderModes", std::move(encoderModes)}};
}

} // namespace vv
