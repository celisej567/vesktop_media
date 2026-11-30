// H.264 / H.265 decoding through FFmpeg: our own build next to the module first, then the host process' libffmpeg
// (Electron ships Chromium's, with H.264), then a system libavcodec. Loaded at runtime, used through the stable
// public API plus the long unchanged leading fields of AVPacket / AVFrame.
#pragma once

#include <api/video_codecs/video_decoder.h>

#include <memory>
#include <string>
#include <vector>
#include <cstdint>

namespace vv {

enum class FfmpegCodec { H264, H265 };

struct VideoDecoderPreference {
    std::string backend;
    std::string device;

    bool operator==(const VideoDecoderPreference&) const = default;
};

struct FfmpegDecodeMode {
    int profileId;
    int width;
    int height;
    unsigned formatIndex;

    bool operator==(const FfmpegDecodeMode&) const = default;
};

struct FfmpegDecodeBackend {
    std::string name;
    bool declared;
    uint64_t initialized;
    uint64_t processed;
    uint64_t dmaBufExportProbes;
    uint64_t dmaBufExports;
    std::vector<std::string> readbackFormats;
    std::vector<FfmpegDecodeMode> observedModes;
};

const char* FfmpegReadbackFormatName(unsigned index);
unsigned FfmpegReadbackBitDepth(unsigned index);

bool FfmpegCanDecode(FfmpegCodec codec);
std::vector<FfmpegDecodeBackend> FfmpegDecodeBackends(FfmpegCodec codec);
std::unique_ptr<webrtc::VideoDecoder> CreateFfmpegDecoder(FfmpegCodec codec, const VideoDecoderPreference& preference);

} // namespace vv
