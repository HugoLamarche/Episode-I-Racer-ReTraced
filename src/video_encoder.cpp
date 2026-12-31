#include "video_encoder.h"

#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <memory>

namespace {

uint32_t alignUp(uint32_t v, uint32_t a) { return a > 1 ? (v + a - 1) / a * a : v; }


// A video profile and what hangs off it (its codec's, the usage), kept in one place: Vulkan
// structures point at each other.
struct Profile {
    VkVideoEncodeUsageInfoKHR usage{VK_STRUCTURE_TYPE_VIDEO_ENCODE_USAGE_INFO_KHR};
    VkVideoEncodeH264ProfileInfoKHR h264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PROFILE_INFO_KHR};
    VkVideoEncodeH265ProfileInfoKHR h265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PROFILE_INFO_KHR};
    VkVideoEncodeAV1ProfileInfoKHR av1{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PROFILE_INFO_KHR};
    VkVideoProfileInfoKHR profile{VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR};
    VkVideoProfileListInfoKHR list{VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR};

    Profile(VideoCodec codec, bool hdr, bool chroma444, VideoEncoder::Config::Tuning tuning) {
        usage.videoUsageHints = VK_VIDEO_ENCODE_USAGE_RECORDING_BIT_KHR;
        usage.videoContentHints = VK_VIDEO_ENCODE_CONTENT_RENDERED_BIT_KHR;
        switch (tuning) {
        case VideoEncoder::Config::Tuning::Default: usage.tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_DEFAULT_KHR; break;
        case VideoEncoder::Config::Tuning::HighQuality: usage.tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR; break;
        case VideoEncoder::Config::Tuning::LowLatency: usage.tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR; break;
        case VideoEncoder::Config::Tuning::UltraLowLatency: usage.tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_ULTRA_LOW_LATENCY_KHR; break;
        case VideoEncoder::Config::Tuning::Lossless: usage.tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_LOSSLESS_KHR; break;
        }
        profile.chromaSubsampling = chroma444 ? VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR : VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
        profile.lumaBitDepth = profile.chromaBitDepth = hdr ? VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR : VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
        switch (codec) {
        case VideoCodec::H264:
            profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
            h264.stdProfileIdc = chroma444 ? STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE : STD_VIDEO_H264_PROFILE_IDC_HIGH;
            h264.pNext = &usage;
            profile.pNext = &h264;
            break;
        case VideoCodec::H265:
            profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
            h265.stdProfileIdc = chroma444 ? STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS
                                 : hdr     ? STD_VIDEO_H265_PROFILE_IDC_MAIN_10
                                           : STD_VIDEO_H265_PROFILE_IDC_MAIN;
            h265.pNext = &usage;
            profile.pNext = &h265;
            break;
        case VideoCodec::AV1:
            profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
            av1.stdProfile = STD_VIDEO_AV1_PROFILE_MAIN;
            av1.pNext = &usage;
            profile.pNext = &av1;
            break;
        }
        list.profileCount = 1;
        list.pProfiles = &profile;
    }
    Profile(const Profile&) = delete;
};

// A profile's capabilities (and its codec's).
struct Capabilities {
    VkVideoEncodeH264CapabilitiesKHR h264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
    VkVideoEncodeH265CapabilitiesKHR h265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR};
    VkVideoEncodeAV1CapabilitiesKHR av1{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR};
    VkVideoEncodeCapabilitiesKHR encode{VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR};
    VkVideoCapabilitiesKHR video{VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR};

    bool query(VkPhysicalDevice device, VideoCodec codec, const Profile& profile) {
        encode.pNext = codec == VideoCodec::H264 ? static_cast<void*>(&h264)
                     : codec == VideoCodec::H265 ? static_cast<void*>(&h265)
                                                 : static_cast<void*>(&av1);
        video.pNext = &encode;
        return vkGetPhysicalDeviceVideoCapabilitiesKHR(device, &profile.profile, &video) == VK_SUCCESS;
    }
};

// The lowest level (and tier) that holds the stream: its picture size, its luma rate, its peak
// bitrate (bits per second; 0: unknown, the high tier). The rate control is checked against it.
struct Level {
    int index; // into the codec's table
    bool highTier;
};
StdVideoH264LevelIdc h264Level(uint64_t frameMbs, uint64_t mbRate, uint64_t bitrate, bool chroma444) {
    struct Row {
        StdVideoH264LevelIdc idc;
        uint64_t mbps, fs, kbps;
    };
    static const Row rows[] = {{STD_VIDEO_H264_LEVEL_IDC_4_1, 245760, 8192, 50000},    {STD_VIDEO_H264_LEVEL_IDC_4_2, 522240, 8704, 50000},
                               {STD_VIDEO_H264_LEVEL_IDC_5_0, 589824, 22080, 135000},  {STD_VIDEO_H264_LEVEL_IDC_5_1, 983040, 36864, 240000},
                               {STD_VIDEO_H264_LEVEL_IDC_5_2, 2073600, 36864, 240000}, {STD_VIDEO_H264_LEVEL_IDC_6_0, 4177920, 139264, 240000},
                               {STD_VIDEO_H264_LEVEL_IDC_6_1, 8355840, 139264, 480000}, {STD_VIDEO_H264_LEVEL_IDC_6_2, 16711680, 139264, 800000}};
    const uint64_t factor = chroma444 ? 4000 : 1250; // High: 1.25x the base bitrates, High 4:4:4 4x (bits per kbit)
    for (const Row& r : rows)
        if (frameMbs <= r.fs && mbRate <= r.mbps && (bitrate == 0 || bitrate <= r.kbps * factor)) return r.idc;
    return STD_VIDEO_H264_LEVEL_IDC_6_2;
}
Level h265Level(uint64_t lumaPs, uint64_t lumaRate, uint64_t bitrate, bool chroma444) {
    struct Row {
        uint64_t ps, rate, mainKbps, highKbps;
    };
    static const Row rows[] = {{2228224, 133693440, 20000, 50000},    {8912896, 267386880, 25000, 100000},  {8912896, 534773760, 40000, 160000},
                               {8912896, 1069547520, 60000, 240000},  {35651584, 1069547520, 60000, 240000}, {35651584, 2139095040, 120000, 480000},
                               {35651584, 4278190080ull, 240000, 800000}};
    const uint64_t factor = chroma444 ? 2000 : 1000; // (4:4:4's format factor, about)
    const int count = int(sizeof(rows) / sizeof(rows[0]));
    for (int i = 0; i < count; ++i) {
        const Row& r = rows[i];
        if (lumaPs > r.ps || lumaRate > r.rate) continue;
        if (bitrate && bitrate <= r.mainKbps * factor) return {i, false};
        if (!bitrate || bitrate <= r.highKbps * factor) return {i, true};
    }
    return {count - 1, true};
}
StdVideoH265LevelIdc h265LevelIdc(int index) {
    static const StdVideoH265LevelIdc idc[] = {STD_VIDEO_H265_LEVEL_IDC_4_1, STD_VIDEO_H265_LEVEL_IDC_5_0, STD_VIDEO_H265_LEVEL_IDC_5_1,
                                              STD_VIDEO_H265_LEVEL_IDC_5_2, STD_VIDEO_H265_LEVEL_IDC_6_0, STD_VIDEO_H265_LEVEL_IDC_6_1,
                                              STD_VIDEO_H265_LEVEL_IDC_6_2};
    return idc[index];
}
Level av1Level(uint64_t lumaPs, uint64_t lumaRate, uint64_t bitrate) {
    struct Row {
        uint64_t ps, rate, mainMbps, highMbps;
    };
    static const Row rows[] = {{2359296, 70778880, 12, 30},           {2359296, 141557760, 20, 50},          {8912896, 267386880, 30, 100},
                               {8912896, 534773760, 40, 160},         {8912896, 1069547520, 60, 240},        {35651584, 1069547520, 60, 240},
                               {35651584, 2139095040, 100, 480},      {35651584, 4278190080ull, 160, 800}};
    const int count = int(sizeof(rows) / sizeof(rows[0]));
    for (int i = 0; i < count; ++i) {
        const Row& r = rows[i];
        if (lumaPs > r.ps || lumaRate > r.rate) continue;
        if (bitrate && bitrate <= r.mainMbps * 1000000) return {i, false};
        if (!bitrate || bitrate <= r.highMbps * 1000000) return {i, true};
    }
    return {count - 1, true};
}
StdVideoAV1Level av1LevelIdc(int index) {
    static const StdVideoAV1Level idc[] = {STD_VIDEO_AV1_LEVEL_4_0, STD_VIDEO_AV1_LEVEL_4_1, STD_VIDEO_AV1_LEVEL_5_0, STD_VIDEO_AV1_LEVEL_5_1,
                                          STD_VIDEO_AV1_LEVEL_5_2, STD_VIDEO_AV1_LEVEL_6_0, STD_VIDEO_AV1_LEVEL_6_1, STD_VIDEO_AV1_LEVEL_6_2};
    return idc[index];
}

bool codecOn(const Gpu& gpu, VideoCodec codec) {
    return codec == VideoCodec::H264 ? gpu.encodeH264 : codec == VideoCodec::H265 ? gpu.encodeH265 : gpu.encodeAV1;
}

uint32_t memoryType(VkPhysicalDevice device, uint32_t bits, VkMemoryPropertyFlags wanted) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(device, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if (bits & (1u << i)) return i;
    return 0;
}

// The rate control as set at the start (and given again with each frame).
struct RateControl {
    VkVideoEncodeH264RateControlInfoKHR h264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_INFO_KHR};
    VkVideoEncodeH265RateControlInfoKHR h265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_INFO_KHR};
    VkVideoEncodeAV1RateControlInfoKHR av1{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_INFO_KHR};
    VkVideoEncodeH264RateControlLayerInfoKHR h264Layer{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeH265RateControlLayerInfoKHR h265Layer{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeAV1RateControlLayerInfoKHR av1Layer{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeRateControlLayerInfoKHR layer{VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_LAYER_INFO_KHR};
    VkVideoEncodeRateControlInfoKHR info{VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR};

    RateControl(const VideoEncoder::Config& c, uint32_t modes, uint64_t maxBitrate) {
        const uint32_t gop = std::max(c.gopFrames, 1u);
        h264.flags = VK_VIDEO_ENCODE_H264_RATE_CONTROL_REGULAR_GOP_BIT_KHR | VK_VIDEO_ENCODE_H264_RATE_CONTROL_REFERENCE_PATTERN_FLAT_BIT_KHR;
        h264.gopFrameCount = h264.idrPeriod = gop;
        h264.temporalLayerCount = 1;
        h265.flags = VK_VIDEO_ENCODE_H265_RATE_CONTROL_REGULAR_GOP_BIT_KHR | VK_VIDEO_ENCODE_H265_RATE_CONTROL_REFERENCE_PATTERN_FLAT_BIT_KHR;
        h265.gopFrameCount = h265.idrPeriod = gop;
        h265.subLayerCount = 1;
        av1.flags = VK_VIDEO_ENCODE_AV1_RATE_CONTROL_REGULAR_GOP_BIT_KHR | VK_VIDEO_ENCODE_AV1_RATE_CONTROL_REFERENCE_PATTERN_FLAT_BIT_KHR;
        av1.gopFrameCount = av1.keyFramePeriod = gop;
        av1.temporalLayerCount = 1;
        info.pNext = c.codec == VideoCodec::H264 ? static_cast<const void*>(&h264)
                   : c.codec == VideoCodec::H265 ? static_cast<const void*>(&h265)
                                                 : static_cast<const void*>(&av1);
        // (each codec's own layer settings with it) AV1: its q index kept at 10 or more (near lossless
        // already): NVIDIA's encoder, at the lowest ones under rate control (10-bit, CBR), may change a
        // frame's transform mode in its header without coding its tiles so (a corrupt frame).
        av1Layer.useMinQIndex = VK_TRUE;
        av1Layer.minQIndex = {10, 10, 10};
        layer.pNext = c.codec == VideoCodec::H264 ? static_cast<const void*>(&h264Layer)
                    : c.codec == VideoCodec::H265 ? static_cast<const void*>(&h265Layer)
                                                  : static_cast<const void*>(&av1Layer);
        const uint64_t top = maxBitrate ? maxBitrate : UINT64_MAX;
        layer.averageBitrate = std::min<uint64_t>(c.bitrate, top);
        layer.maxBitrate = std::min<uint64_t>(std::max(c.maxBitrate, c.bitrate), top);
        layer.frameRateNumerator = std::max(c.fps, 1u);
        layer.frameRateDenominator = 1;
        using Rate = VideoEncoder::Config::Rate;
        if (c.rate == Rate::ConstantQp && (modes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR)) {
            info.rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
        } else if (c.rate == Rate::CBR && (modes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR)) {
            info.rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR;
            layer.maxBitrate = layer.averageBitrate;
        } else if (modes & VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) {
            info.rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
        } else {
            info.rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR;
        }
        const bool layered = info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR ||
                             info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
        info.layerCount = layered ? 1 : 0;
        info.pLayers = layered ? &layer : nullptr;
        info.virtualBufferSizeInMs = layered ? std::max(c.bufferMs, 100u) : 0;
        info.initialVirtualBufferSizeInMs = layered ? info.virtualBufferSizeInMs / 2 : 0;
    }
    RateControl(const RateControl&) = delete;
};

} // namespace

const char* VideoEncoder::codecName(VideoCodec codec) {
    return codec == VideoCodec::H264 ? "H.264" : codec == VideoCodec::H265 ? "H.265 (HEVC)" : "AV1";
}

bool VideoEncoder::available(const Gpu& gpu, VideoCodec codec, bool hdr, bool chroma444) {
    return qualityLevels(gpu, codec, hdr, chroma444) > 0;
}

VkExtent2D VideoEncoder::sizeAlignment(const Gpu& gpu, VideoCodec codec, bool hdr) {
    if (codec != VideoCodec::AV1 || !codecOn(gpu, codec)) return {2, 2};
    Profile profile(codec, hdr, false, Config::Tuning::Default);
    Capabilities caps;
    if (!caps.query(gpu.physicalDevice, codec, profile)) return {8, 8};
    return {std::max(caps.av1.codedPictureAlignment.width, 2u), std::max(caps.av1.codedPictureAlignment.height, 2u)};
}

uint64_t VideoEncoder::maxBitrate(const Gpu& gpu, VideoCodec codec, bool hdr, bool chroma444) {
    if (!codecOn(gpu, codec) || (hdr && codec == VideoCodec::H264) || (chroma444 && codec == VideoCodec::AV1)) return 0;
    Profile profile(codec, hdr, chroma444, Config::Tuning::Default);
    Capabilities caps;
    return caps.query(gpu.physicalDevice, codec, profile) ? caps.encode.maxBitrate : 0;
}

uint32_t VideoEncoder::qualityLevels(const Gpu& gpu, VideoCodec codec, bool hdr, bool chroma444) {
    if (!codecOn(gpu, codec) || (hdr && codec == VideoCodec::H264) || (chroma444 && codec == VideoCodec::AV1)) return 0;
    Profile profile(codec, hdr, chroma444, Config::Tuning::Default);
    Capabilities caps;
    if (!caps.query(gpu.physicalDevice, codec, profile)) return 0;
    return std::max(caps.encode.maxQualityLevels, 1u);
}

bool VideoEncoder::init(Gpu& gpu, const Config& config, std::string& error) {
    shutdown();
    gpu_ = &gpu;
    config_ = config;
    const VkDevice device = gpu.device;
    if (!codecOn(gpu, config.codec)) {
        error = std::string(codecName(config.codec)) + " encoding is not available on this GPU";
        return false;
    }
    if (config.hdr && config.codec == VideoCodec::H264) {
        error = "H.264 is 8-bit only here: no HDR";
        return false;
    }
    if (config.chroma444 && config.codec == VideoCodec::AV1) {
        error = "AV1 is 4:2:0 only here";
        return false;
    }

    // The profile (with the tuning asked for; the driver's default when it does not take it).
    auto profileHolder = std::make_unique<Profile>(config.codec, config.hdr, config.chroma444, config.tuning);
    Capabilities caps;
    if (!caps.query(gpu.physicalDevice, config.codec, *profileHolder)) {
        profileHolder = std::make_unique<Profile>(config.codec, config.hdr, config.chroma444, Config::Tuning::Default);
        config_.tuning = Config::Tuning::Default;
        if (!caps.query(gpu.physicalDevice, config.codec, *profileHolder)) {
            error = std::string("this GPU does not encode ") + codecName(config.codec) + (config.hdr ? " 10-bit" : " 8-bit") +
                    (config.chroma444 ? " 4:4:4" : "");
            return false;
        }
    }
    const Profile& profile = *profileHolder;
    rateControlModes_ = caps.encode.rateControlModes;
    maxBitrate_ = caps.encode.maxBitrate;
    if (config_.qualityLevel >= caps.encode.maxQualityLevels) config_.qualityLevel = caps.encode.maxQualityLevels ? caps.encode.maxQualityLevels - 1 : 0;

    // The coded size: the picture's, aligned as the codec and the driver want (cropped back).
    // The coded size: the picture's, aligned as the codec wants (cropped back: H.264 / H.265 in their
    // headers; AV1 is coded at its alignment, a size players show as it is). The images: aligned to
    // the driver's access granularity as well.
    VkExtent2D align{1, 1};
    if (config.codec == VideoCodec::H264) align = {16, 16};
    if (config.codec == VideoCodec::H265) align = {8, 8};
    if (config.codec == VideoCodec::AV1)
        align = {std::max(caps.av1.codedPictureAlignment.width, 1u), std::max(caps.av1.codedPictureAlignment.height, 1u)};
    coded_ = {alignUp(std::max(config.width, caps.video.minCodedExtent.width), align.width),
              alignUp(std::max(config.height, caps.video.minCodedExtent.height), align.height)};
    images_ = {alignUp(coded_.width, std::max(caps.video.pictureAccessGranularity.width, 1u)),
               alignUp(coded_.height, std::max(caps.video.pictureAccessGranularity.height, 1u))};
    av1Alignment_ = config.codec == VideoCodec::AV1 ? align : VkExtent2D{1, 1};
    if (coded_.width > caps.video.maxCodedExtent.width || coded_.height > caps.video.maxCodedExtent.height) {
        error = "the recording is larger than the encoder takes (" + std::to_string(caps.video.maxCodedExtent.width) + "x" +
                std::to_string(caps.video.maxCodedExtent.height) + ")";
        return false;
    }
    if (config.codec == VideoCodec::H265) {
        const VkVideoEncodeH265CtbSizeFlagsKHR ctb = caps.h265.ctbSizes;
        ctbLog2_ = (ctb & VK_VIDEO_ENCODE_H265_CTB_SIZE_64_BIT_KHR) ? 6 : (ctb & VK_VIDEO_ENCODE_H265_CTB_SIZE_32_BIT_KHR) ? 5 : 4;
    }
    if (config.codec == VideoCodec::AV1) av1NameMask_ = caps.av1.singleReferenceNameMask ? caps.av1.singleReferenceNameMask : 1;

    // The picture formats the driver encodes from and keeps its references in.
    auto formats = [&](VkImageUsageFlags usage) {
        VkPhysicalDeviceVideoFormatInfoKHR info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR};
        info.pNext = &profile.list;
        info.imageUsage = usage;
        uint32_t count = 0;
        vkGetPhysicalDeviceVideoFormatPropertiesKHR(gpu.physicalDevice, &info, &count, nullptr);
        std::vector<VkVideoFormatPropertiesKHR> props(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
        if (count) vkGetPhysicalDeviceVideoFormatPropertiesKHR(gpu.physicalDevice, &info, &count, props.data());
        return props;
    };
    const VkFormat wanted = config.chroma444 ? (config.hdr ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_444_UNORM)
                                             : (config.hdr ? VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16 : VK_FORMAT_G8_B8R8_2PLANE_420_UNORM);
    for (const VkVideoFormatPropertiesKHR& p : formats(VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR))
        if (p.format == wanted) pictureFormat_ = wanted;
    const auto dpbFormats = formats(VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR);
    if (!dpbFormats.empty()) dpbFormat_ = dpbFormats[0].format;
    if (pictureFormat_ == VK_FORMAT_UNDEFINED || dpbFormat_ == VK_FORMAT_UNDEFINED) {
        error = "the encoder does not take this picture format";
        return false;
    }

    // The session and its memory.
    VkVideoEncodeH264SessionCreateInfoKHR h264Session{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_CREATE_INFO_KHR};
    VkVideoEncodeH265SessionCreateInfoKHR h265Session{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_CREATE_INFO_KHR};
    VkVideoEncodeAV1SessionCreateInfoKHR av1Session{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_CREATE_INFO_KHR};
    VkVideoSessionCreateInfoKHR sessionInfo{VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR};
    sessionInfo.pNext = config.codec == VideoCodec::H264 ? static_cast<const void*>(&h264Session)
                      : config.codec == VideoCodec::H265 ? static_cast<const void*>(&h265Session)
                                                         : static_cast<const void*>(&av1Session);
    sessionInfo.queueFamilyIndex = gpu.encodeQueueFamily;
    sessionInfo.pVideoProfile = &profile.profile;
    sessionInfo.pictureFormat = pictureFormat_;
    sessionInfo.maxCodedExtent = coded_;
    sessionInfo.referencePictureFormat = dpbFormat_;
    sessionInfo.maxDpbSlots = std::min(2u, caps.video.maxDpbSlots);
    sessionInfo.maxActiveReferencePictures = std::min(1u, caps.video.maxActiveReferencePictures);
    sessionInfo.pStdHeaderVersion = &caps.video.stdHeaderVersion;
    if (vkCreateVideoSessionKHR(device, &sessionInfo, nullptr, &session_) != VK_SUCCESS) {
        session_ = VK_NULL_HANDLE;
        error = "could not start the video encoder (its session)";
        return false;
    }
    uint32_t requirementCount = 0;
    vkGetVideoSessionMemoryRequirementsKHR(device, session_, &requirementCount, nullptr);
    std::vector<VkVideoSessionMemoryRequirementsKHR> requirements(requirementCount, {VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR});
    vkGetVideoSessionMemoryRequirementsKHR(device, session_, &requirementCount, requirements.data());
    std::vector<VkBindVideoSessionMemoryInfoKHR> binds;
    for (const VkVideoSessionMemoryRequirementsKHR& r : requirements) {
        VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocInfo.allocationSize = r.memoryRequirements.size;
        allocInfo.memoryTypeIndex = memoryType(gpu.physicalDevice, r.memoryRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (vkAllocateMemory(device, &allocInfo, nullptr, &memory) != VK_SUCCESS) {
            error = "out of video memory for the encoder";
            shutdown();
            return false;
        }
        sessionMemory_.push_back(memory);
        VkBindVideoSessionMemoryInfoKHR bind{VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR};
        bind.memoryBindIndex = r.memoryBindIndex;
        bind.memory = memory;
        bind.memorySize = r.memoryRequirements.size;
        binds.push_back(bind);
    }
    if (!binds.empty() && vkBindVideoSessionMemoryKHR(device, session_, uint32_t(binds.size()), binds.data()) != VK_SUCCESS) {
        error = "could not give the encoder its memory";
        shutdown();
        return false;
    }

    // The codec's parameters (what a decoder needs first): colour, size, profile, level.
    const bool hdr = config.hdr;
    const uint32_t cropRight = coded_.width - config.width, cropBottom = coded_.height - config.height;
    const uint64_t lumaRate = uint64_t(coded_.width) * coded_.height * std::max(config.fps, 1u);
    const uint64_t lumaPs = uint64_t(coded_.width) * coded_.height;
    uint64_t peak = 0;
    if (config.rate == Config::Rate::VBR) peak = std::max(config.maxBitrate, config.bitrate);
    else if (config.rate == Config::Rate::CBR) peak = config.bitrate;
    if (caps.encode.maxBitrate) peak = std::min<uint64_t>(peak, caps.encode.maxBitrate);
    VkVideoEncodeQualityLevelInfoKHR quality{VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_INFO_KHR};
    quality.qualityLevel = config_.qualityLevel;
    VkVideoSessionParametersCreateInfoKHR paramsInfo{VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR};
    paramsInfo.videoSession = session_;

    // H.264
    StdVideoH264SequenceParameterSetVui vui264{};
    StdVideoH264SequenceParameterSet sps264{};
    StdVideoH264PictureParameterSet pps264{};
    VkVideoEncodeH264SessionParametersAddInfoKHR add264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR};
    VkVideoEncodeH264SessionParametersCreateInfoKHR params264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR};
    // H.265
    StdVideoH265ProfileTierLevel ptl265{};
    StdVideoH265DecPicBufMgr dpbm265{};
    StdVideoH265VideoParameterSet vps265{};
    StdVideoH265SequenceParameterSetVui vui265{};
    StdVideoH265SequenceParameterSet sps265{};
    StdVideoH265PictureParameterSet pps265{};
    VkVideoEncodeH265SessionParametersAddInfoKHR add265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR};
    VkVideoEncodeH265SessionParametersCreateInfoKHR params265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR};
    // AV1
    StdVideoAV1ColorConfig color1{};
    StdVideoAV1SequenceHeader seq1{};
    StdVideoEncodeAV1OperatingPointInfo op1{};
    VkVideoEncodeAV1SessionParametersCreateInfoKHR params1{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_SESSION_PARAMETERS_CREATE_INFO_KHR};

    switch (config.codec) {
    case VideoCodec::H264: {
        vui264.flags.video_signal_type_present_flag = 1;
        vui264.flags.color_description_present_flag = 1;
        vui264.video_format = 5; // unspecified
        vui264.colour_primaries = 1;
        vui264.transfer_characteristics = 1;
        vui264.matrix_coefficients = 1;
        sps264.flags.direct_8x8_inference_flag = 1;
        sps264.flags.frame_mbs_only_flag = 1;
        sps264.flags.vui_parameters_present_flag = 1;
        sps264.flags.frame_cropping_flag = (cropRight || cropBottom) ? 1 : 0;
        sps264.profile_idc = profile.h264.stdProfileIdc;
        const uint64_t mbs = uint64_t(coded_.width / 16) * (coded_.height / 16), mbRate = mbs * std::max(config.fps, 1u);
        sps264.level_idc = h264Level(mbs, mbRate, peak, config.chroma444);
        sps264.chroma_format_idc = config.chroma444 ? STD_VIDEO_H264_CHROMA_FORMAT_IDC_444 : STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
        sps264.log2_max_frame_num_minus4 = 4;
        sps264.pic_order_cnt_type = STD_VIDEO_H264_POC_TYPE_0;
        sps264.log2_max_pic_order_cnt_lsb_minus4 = 4;
        sps264.max_num_ref_frames = 1;
        sps264.pic_width_in_mbs_minus1 = coded_.width / 16 - 1;
        sps264.pic_height_in_map_units_minus1 = coded_.height / 16 - 1;
        const uint32_t cropUnit = config.chroma444 ? 1 : 2;
        sps264.frame_crop_right_offset = cropRight / cropUnit;
        sps264.frame_crop_bottom_offset = cropBottom / cropUnit;
        sps264.pSequenceParameterSetVui = &vui264;
        pps264.flags.entropy_coding_mode_flag = config.chroma444 ? 0 : 1; // CABAC (4:4:4: CAVLC, all the driver takes)
        pps264.flags.transform_8x8_mode_flag = 1;
        pps264.flags.deblocking_filter_control_present_flag = 1;
        add264.stdSPSCount = 1;
        add264.pStdSPSs = &sps264;
        add264.stdPPSCount = 1;
        add264.pStdPPSs = &pps264;
        params264.maxStdSPSCount = 1;
        params264.maxStdPPSCount = 1;
        params264.pParametersAddInfo = &add264;
        params264.pNext = &quality;
        paramsInfo.pNext = &params264;
        break;
    }
    case VideoCodec::H265: {
        ptl265.flags.general_progressive_source_flag = 1;
        ptl265.flags.general_frame_only_constraint_flag = 1;
        ptl265.general_profile_idc = profile.h265.stdProfileIdc;
        const Level level = h265Level(lumaPs, lumaRate, peak, config.chroma444);
        ptl265.flags.general_tier_flag = level.highTier ? 1 : 0;
        ptl265.general_level_idc = h265LevelIdc(level.index);
        dpbm265.max_dec_pic_buffering_minus1[0] = 1;
        vps265.flags.vps_temporal_id_nesting_flag = 1;
        vps265.flags.vps_sub_layer_ordering_info_present_flag = 1;
        vps265.pDecPicBufMgr = &dpbm265;
        vps265.pProfileTierLevel = &ptl265;
        vui265.flags.video_signal_type_present_flag = 1;
        vui265.flags.colour_description_present_flag = 1;
        vui265.video_format = 5;
        vui265.colour_primaries = hdr ? 9 : 1;          // BT.2020 / BT.709
        vui265.transfer_characteristics = hdr ? 16 : 1; // PQ / BT.709
        vui265.matrix_coeffs = hdr ? 9 : 1;             // BT.2020 non-constant / BT.709
        sps265.flags.sps_temporal_id_nesting_flag = 1;
        sps265.flags.sps_sub_layer_ordering_info_present_flag = 1;
        sps265.flags.amp_enabled_flag = 1;
        sps265.flags.sample_adaptive_offset_enabled_flag = 1;
        sps265.flags.strong_intra_smoothing_enabled_flag = 1;
        sps265.flags.vui_parameters_present_flag = 1;
        sps265.flags.conformance_window_flag = (cropRight || cropBottom) ? 1 : 0;
        sps265.chroma_format_idc = config.chroma444 ? STD_VIDEO_H265_CHROMA_FORMAT_IDC_444 : STD_VIDEO_H265_CHROMA_FORMAT_IDC_420;
        sps265.pic_width_in_luma_samples = coded_.width;
        sps265.pic_height_in_luma_samples = coded_.height;
        sps265.bit_depth_luma_minus8 = sps265.bit_depth_chroma_minus8 = hdr ? 2 : 0;
        sps265.log2_max_pic_order_cnt_lsb_minus4 = 4;
        sps265.log2_min_luma_coding_block_size_minus3 = 0;
        sps265.log2_diff_max_min_luma_coding_block_size = uint8_t(ctbLog2_ - 3);
        const VkVideoEncodeH265TransformBlockSizeFlagsKHR tb = caps.h265.transformBlockSizes;
        const uint32_t minTb = (tb & VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_4_BIT_KHR) ? 2 : (tb & VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_8_BIT_KHR) ? 3 : 4;
        const uint32_t maxTb = (tb & VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_32_BIT_KHR) ? 5 : (tb & VK_VIDEO_ENCODE_H265_TRANSFORM_BLOCK_SIZE_16_BIT_KHR) ? 4 : 3;
        sps265.log2_min_luma_transform_block_size_minus2 = uint8_t(minTb - 2);
        sps265.log2_diff_max_min_luma_transform_block_size = uint8_t(std::min(maxTb, ctbLog2_) - minTb);
        sps265.max_transform_hierarchy_depth_inter = sps265.max_transform_hierarchy_depth_intra = uint8_t(ctbLog2_ - minTb);
        const uint32_t cropUnit = config.chroma444 ? 1 : 2;
        sps265.conf_win_right_offset = cropRight / cropUnit;
        sps265.conf_win_bottom_offset = cropBottom / cropUnit;
        sps265.pProfileTierLevel = &ptl265;
        sps265.pDecPicBufMgr = &dpbm265;
        sps265.pSequenceParameterSetVui = &vui265;
        pps265.flags.cu_qp_delta_enabled_flag = 1;
        pps265.flags.pps_loop_filter_across_slices_enabled_flag = 1;
        add265.stdVPSCount = 1;
        add265.pStdVPSs = &vps265;
        add265.stdSPSCount = 1;
        add265.pStdSPSs = &sps265;
        add265.stdPPSCount = 1;
        add265.pStdPPSs = &pps265;
        params265.maxStdVPSCount = params265.maxStdSPSCount = params265.maxStdPPSCount = 1;
        params265.pParametersAddInfo = &add265;
        params265.pNext = &quality;
        paramsInfo.pNext = &params265;
        break;
    }
    case VideoCodec::AV1: {
        color1.flags.color_description_present_flag = 1;
        color1.BitDepth = hdr ? 10 : 8;
        color1.subsampling_x = color1.subsampling_y = 1;
        color1.color_primaries = hdr ? STD_VIDEO_AV1_COLOR_PRIMARIES_BT_2020 : STD_VIDEO_AV1_COLOR_PRIMARIES_BT_709;
        color1.transfer_characteristics = hdr ? STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_SMPTE_2084 : STD_VIDEO_AV1_TRANSFER_CHARACTERISTICS_BT_709;
        color1.matrix_coefficients = hdr ? STD_VIDEO_AV1_MATRIX_COEFFICIENTS_BT_2020_NCL : STD_VIDEO_AV1_MATRIX_COEFFICIENTS_BT_709;
        color1.chroma_sample_position = STD_VIDEO_AV1_CHROMA_SAMPLE_POSITION_UNKNOWN;
        seq1.flags.enable_order_hint = 1;
        seq1.flags.enable_cdef = 1;
        seq1.flags.use_128x128_superblock =
            (caps.av1.superblockSizes & VK_VIDEO_ENCODE_AV1_SUPERBLOCK_SIZE_64_BIT_KHR) ? 0 : 1;
        seq1.seq_profile = STD_VIDEO_AV1_PROFILE_MAIN;
        seq1.frame_width_bits_minus_1 = 15;
        seq1.frame_height_bits_minus_1 = 15;
        seq1.max_frame_width_minus_1 = uint16_t(coded_.width - 1);
        seq1.max_frame_height_minus_1 = uint16_t(coded_.height - 1);
        seq1.order_hint_bits_minus_1 = 6;
        seq1.seq_force_integer_mv = STD_VIDEO_AV1_SELECT_INTEGER_MV;
        seq1.seq_force_screen_content_tools = STD_VIDEO_AV1_SELECT_SCREEN_CONTENT_TOOLS;
        seq1.pColorConfig = &color1;
        const Level level = av1Level(lumaPs, lumaRate, peak);
        op1.seq_level_idx = uint8_t(av1LevelIdc(level.index));
        op1.seq_tier = level.highTier ? 1 : 0;
        params1.pStdSequenceHeader = &seq1;
        params1.stdOperatingPointCount = 1;
        params1.pStdOperatingPoints = &op1;
        params1.pNext = &quality;
        paramsInfo.pNext = &params1;
        break;
    }
    }
    if (vkCreateVideoSessionParametersKHR(device, &paramsInfo, nullptr, &parameters_) != VK_SUCCESS) {
        parameters_ = VK_NULL_HANDLE;
        error = "the encoder did not take its parameters";
        shutdown();
        return false;
    }
    // The parameters as the encoder writes them (the file's header).
    {
        VkVideoEncodeH264SessionParametersGetInfoKHR get264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_SESSION_PARAMETERS_GET_INFO_KHR};
        get264.writeStdSPS = get264.writeStdPPS = VK_TRUE;
        VkVideoEncodeH265SessionParametersGetInfoKHR get265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_SESSION_PARAMETERS_GET_INFO_KHR};
        get265.writeStdVPS = get265.writeStdSPS = get265.writeStdPPS = VK_TRUE;
        VkVideoEncodeSessionParametersGetInfoKHR get{VK_STRUCTURE_TYPE_VIDEO_ENCODE_SESSION_PARAMETERS_GET_INFO_KHR};
        get.pNext = config.codec == VideoCodec::H264 ? static_cast<const void*>(&get264)
                  : config.codec == VideoCodec::H265 ? static_cast<const void*>(&get265)
                                                     : nullptr;
        get.videoSessionParameters = parameters_;
        size_t size = 0;
        const VkResult sized = vkGetEncodedVideoSessionParametersKHR(device, &get, nullptr, &size, nullptr);
        headers_.resize(size);
        const VkResult got = size ? vkGetEncodedVideoSessionParametersKHR(device, &get, nullptr, &size, headers_.data()) : sized;
        if (!size || got != VK_SUCCESS) {
            error = "the encoder gave no parameters (" + std::to_string(int(sized)) + ", " + std::to_string(int(got)) + ", " +
                    std::to_string(size) + " bytes)";
            shutdown();
            return false;
        }
        headers_.resize(size);
    }

    // Its feedback (where each frame went in its buffer, how long).
    VkQueryPoolVideoEncodeFeedbackCreateInfoKHR feedback{VK_STRUCTURE_TYPE_QUERY_POOL_VIDEO_ENCODE_FEEDBACK_CREATE_INFO_KHR};
    feedback.pNext = &profile.profile;
    feedback.encodeFeedbackFlags =
        VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BUFFER_OFFSET_BIT_KHR | VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN_BIT_KHR;
    VkQueryPoolCreateInfo queryInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    queryInfo.pNext = &feedback;
    queryInfo.queryType = VK_QUERY_TYPE_VIDEO_ENCODE_FEEDBACK_KHR;
    queryInfo.queryCount = Slots;
    if (vkCreateQueryPool(device, &queryInfo, nullptr, &queries_) != VK_SUCCESS) {
        queries_ = VK_NULL_HANDLE;
        error = "the encoder has no feedback";
        shutdown();
        return false;
    }

    // Images, buffers, commands.
    bitstreamSize_ = VkDeviceSize(coded_.width) * coded_.height * (config.chroma444 ? 3 : 2) * (hdr ? 2 : 1) + 65536;
    const VkDeviceSize sizeAlign = std::max<VkDeviceSize>(caps.video.minBitstreamBufferSizeAlignment, 1);
    bitstreamSize_ = (bitstreamSize_ + sizeAlign - 1) / sizeAlign * sizeAlign;
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = gpu.encodeQueueFamily;
    VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &pool_));

    auto videoImage = [&](VkFormat format, VkImageUsageFlags usage, VkImage& image, VmaAllocation& allocation, VkImageView& view) {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.pNext = &profile.list;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {images_.width, images_.height, 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = usage;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VmaAllocationCreateInfo alloc{};
        alloc.usage = VMA_MEMORY_USAGE_AUTO;
        if (vmaCreateImage(gpu.allocator, &info, &alloc, &image, &allocation, nullptr) != VK_SUCCESS) return false;
        VkImageViewUsageCreateInfo viewUsage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        viewUsage.usage = usage & (VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR);
        VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewInfo.pNext = &viewUsage;
        viewInfo.image = image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = format;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        return vkCreateImageView(device, &viewInfo, nullptr, &view) == VK_SUCCESS;
    };
    for (int i = 0; i < 2; ++i) {
        if (!videoImage(dpbFormat_, VK_IMAGE_USAGE_VIDEO_ENCODE_DPB_BIT_KHR, dpb_[i], dpbAllocation_[i], dpbView_[i])) {
            error = "out of video memory for the encoder's references";
            shutdown();
            return false;
        }
    }
    const uint32_t families[2] = {gpu.queueFamily, gpu.encodeQueueFamily};
    auto sharedImage = [&](VkFormat format, VkExtent2D extent, Image& out) {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {extent.width, extent.height, 1};
        info.mipLevels = info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        info.sharingMode = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = 2;
        info.pQueueFamilyIndices = families;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VmaAllocationCreateInfo alloc{};
        alloc.usage = VMA_MEMORY_USAGE_AUTO;
        if (vmaCreateImage(gpu.allocator, &info, &alloc, &out.image, &out.allocation, nullptr) != VK_SUCCESS) return false;
        out.format = format;
        out.extent = extent;
        VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewInfo.image = out.image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = format;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        return vkCreateImageView(device, &viewInfo, nullptr, &out.view) == VK_SUCCESS;
    };
    const VkExtent2D chromaExtent = config.chroma444 ? images_ : VkExtent2D{images_.width / 2, images_.height / 2};
    for (uint32_t i = 0; i < Slots; ++i) {
        Slot& slot = slots_[i];
        bool ok = sharedImage(hdr ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM, images_, slot.luma) &&
                  sharedImage(hdr ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM, chromaExtent, slot.chroma) &&
                  videoImage(pictureFormat_, VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT, slot.picture,
                             slot.pictureAllocation, slot.pictureView);
        if (ok) {
            VkBufferCreateInfo bufferInfo{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bufferInfo.pNext = &profile.list;
            bufferInfo.size = bitstreamSize_;
            bufferInfo.usage = VK_BUFFER_USAGE_VIDEO_ENCODE_DST_BIT_KHR;
            VmaAllocationCreateInfo alloc{};
            alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
            alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VmaAllocationInfo info{};
            ok = vmaCreateBuffer(gpu.allocator, &bufferInfo, &alloc, &slot.bitstream.buffer, &slot.bitstream.allocation, &info) == VK_SUCCESS;
            slot.bitstream.mapped = info.pMappedData;
            slot.bitstream.size = bitstreamSize_;
        }
        if (!ok) {
            error = "out of video memory for the recording";
            shutdown();
            return false;
        }
        VkCommandBufferAllocateInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cmdInfo.commandPool = pool_;
        cmdInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cmdInfo.commandBufferCount = 1;
        VK_CHECK(vkAllocateCommandBuffers(device, &cmdInfo, &slot.cmd));
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK_CHECK(vkCreateFence(device, &fenceInfo, nullptr, &slot.fence));
        VkSemaphoreCreateInfo semInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK_CHECK(vkCreateSemaphore(device, &semInfo, nullptr, &slot.ready));
    }
    // The caller's images: VK_IMAGE_LAYOUT_GENERAL from the start.
    gpu.immediateSubmit([&](VkCommandBuffer cmd) {
        for (Slot& slot : slots_) {
            imageBarrier(cmd, slot.luma.image, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            imageBarrier(cmd, slot.chroma.image, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        }
    });
    submitted_ = collected_ = 0;
    frameInGop_ = idrCount_ = 0;
    started_ = false;
    current_ = 0;
    std::printf("Recording: %s %ux%u (coded %ux%u), %s%s, %u fps\n", codecName(config.codec), config.width, config.height, coded_.width,
                coded_.height, hdr ? "10-bit HDR" : "8-bit SDR", config.chroma444 ? " 4:4:4" : "", config.fps);
    return true;
}

void VideoEncoder::shutdown() {
    if (!gpu_) return;
    const VkDevice device = gpu_->device;
    if (VkQueue queue = gpu_->encodeQueues[config_.queue & 1]) vkQueueWaitIdle(queue);
    for (Slot& slot : slots_) {
        gpu_->destroyImage(slot.luma);
        gpu_->destroyImage(slot.chroma);
        if (slot.pictureView) vkDestroyImageView(device, slot.pictureView, nullptr);
        if (slot.picture) vmaDestroyImage(gpu_->allocator, slot.picture, slot.pictureAllocation);
        gpu_->destroyBuffer(slot.bitstream);
        if (slot.fence) vkDestroyFence(device, slot.fence, nullptr);
        if (slot.ready) vkDestroySemaphore(device, slot.ready, nullptr);
        slot = {};
    }
    for (int i = 0; i < 2; ++i) {
        if (dpbView_[i]) vkDestroyImageView(device, dpbView_[i], nullptr);
        if (dpb_[i]) vmaDestroyImage(gpu_->allocator, dpb_[i], dpbAllocation_[i]);
        dpb_[i] = VK_NULL_HANDLE;
        dpbView_[i] = VK_NULL_HANDLE;
        dpbAllocation_[i] = nullptr;
    }
    if (pool_) vkDestroyCommandPool(device, pool_, nullptr);
    pool_ = VK_NULL_HANDLE;
    if (queries_) vkDestroyQueryPool(device, queries_, nullptr);
    queries_ = VK_NULL_HANDLE;
    if (parameters_) vkDestroyVideoSessionParametersKHR(device, parameters_, nullptr);
    parameters_ = VK_NULL_HANDLE;
    if (session_) vkDestroyVideoSessionKHR(device, session_, nullptr);
    session_ = VK_NULL_HANDLE;
    for (VkDeviceMemory memory : sessionMemory_) vkFreeMemory(device, memory, nullptr);
    sessionMemory_.clear();
    headers_.clear();
    pictureFormat_ = dpbFormat_ = VK_FORMAT_UNDEFINED;
}

bool VideoEncoder::slotFree(std::vector<Packet>& done) {
    collect(done, false);
    for (const Slot& slot : slots_)
        if (!slot.busy) return true;
    return false;
}

int VideoEncoder::beginFrame(std::vector<Packet>& done) {
    collect(done, false);
    for (uint32_t i = 0; i < Slots; ++i)
        if (!slots_[i].busy) return int(i);
    // All encoding: the oldest one's turn to finish.
    uint32_t oldest = 0;
    for (uint32_t i = 1; i < Slots; ++i)
        if (slots_[i].order < slots_[oldest].order) oldest = i;
    vkWaitForFences(gpu_->device, 1, &slots_[oldest].fence, VK_TRUE, UINT64_MAX);
    collect(done, false);
    return int(oldest);
}

void VideoEncoder::collect(std::vector<Packet>& done, bool wait) {
    // In the order they went in.
    for (;;) {
        int next = -1;
        for (uint32_t i = 0; i < Slots; ++i)
            if (slots_[i].busy && slots_[i].order == collected_) next = int(i);
        if (next < 0) return;
        Slot& slot = slots_[next];
        if (wait) vkWaitForFences(gpu_->device, 1, &slot.fence, VK_TRUE, UINT64_MAX);
        else if (vkGetFenceStatus(gpu_->device, slot.fence) != VK_SUCCESS) return;
        finish(slot, uint32_t(next), done);
    }
}

void VideoEncoder::finish(Slot& slot, uint32_t index, std::vector<Packet>& done) {
    slot.busy = false;
    ++collected_;
    uint32_t result[3] = {}; // offset, bytes, status (32-bit: what the drivers write)
    const VkResult got = vkGetQueryPoolResults(gpu_->device, queries_, index, 1, sizeof(result), result, sizeof(result),
                                               VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
    if (got != VK_SUCCESS || int32_t(result[2]) <= 0 || uint64_t(result[0]) + result[1] > bitstreamSize_) {
        std::printf("Recording: a frame failed to encode (got %d, offset %llu, bytes %llu, status %lld, buffer %llu)\n", int(got),
                    (unsigned long long)result[0], (unsigned long long)result[1], (long long)int32_t(result[2]), (unsigned long long)bitstreamSize_);
        keyNext_ = dropUntilKey_ = true;
        return;
    }
    if (dropUntilKey_) {
        if (!slot.key) return; // (refers to the frame lost)
        dropUntilKey_ = false;
    }
    vmaInvalidateAllocation(gpu_->allocator, slot.bitstream.allocation, 0, VK_WHOLE_SIZE);
    Packet packet;
    const uint8_t* bytes = static_cast<const uint8_t*>(slot.bitstream.mapped) + result[0];
    packet.data.assign(bytes, bytes + result[1]);
    packet.key = slot.key;
    packet.time = slot.time;
    done.push_back(std::move(packet));
}

void VideoEncoder::encode(int index, int64_t time, bool key) {
    Slot& slot = slots_[index];
    key = key || keyNext_ || !started_ || frameInGop_ >= std::max(config_.gopFrames, 1u);
    keyNext_ = false;
    if (key) frameInGop_ = 0;
    VK_CHECK(vkResetFences(gpu_->device, 1, &slot.fence));
    VK_CHECK(vkResetCommandBuffer(slot.cmd, 0));
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(slot.cmd, &beginInfo));
    recordPicture(slot.cmd, slot, uint32_t(index), key);
    VK_CHECK(vkEndCommandBuffer(slot.cmd));

    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = slot.ready;
    wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cmdInfo.commandBuffer = slot.cmd;
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.waitSemaphoreInfoCount = 1;
    submit.pWaitSemaphoreInfos = &wait;
    submit.commandBufferInfoCount = 1;
    submit.pCommandBufferInfos = &cmdInfo;
    VK_CHECK(vkQueueSubmit2(gpu_->encodeQueues[config_.queue & 1], 1, &submit, slot.fence));
    slot.busy = true;
    slot.key = key;
    slot.time = time;
    slot.order = submitted_++;
    ++frameInGop_;
}

void VideoEncoder::recordPicture(VkCommandBuffer cmd, Slot& slot, uint32_t index, bool key) {
    const VideoCodec codec = config_.codec;
    // The caller's planes into the encoder's picture (its old contents not needed).
    imageBarrier(cmd, slot.picture, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_COPY_BIT,
                 VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy copies[2]{};
    copies[0].srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copies[0].dstSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1};
    copies[0].extent = {coded_.width, coded_.height, 1};
    vkCmdCopyImage(cmd, slot.luma.image, VK_IMAGE_LAYOUT_GENERAL, slot.picture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copies[0]);
    copies[1].srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copies[1].dstSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1};
    copies[1].extent = config_.chroma444 ? VkExtent3D{coded_.width, coded_.height, 1} : VkExtent3D{coded_.width / 2, coded_.height / 2, 1};
    vkCmdCopyImage(cmd, slot.chroma.image, VK_IMAGE_LAYOUT_GENERAL, slot.picture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copies[1]);
    imageBarrier(cmd, slot.picture, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR,
                 VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR);
    if (!started_) {
        for (VkImage dpb : dpb_)
            imageBarrier(cmd, dpb, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR,
                         VK_ACCESS_2_VIDEO_ENCODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR, VK_IMAGE_LAYOUT_UNDEFINED,
                         VK_IMAGE_LAYOUT_VIDEO_ENCODE_DPB_KHR);
    }
    vkCmdResetQueryPool(cmd, queries_, index, 1);

    // The reference pictures: the last one (P frames), and where this one goes.
    const int ref = current_, cur = key ? 0 : (current_ ^ 1);
    VkVideoPictureResourceInfoKHR dpbPictures[2];
    for (int i = 0; i < 2; ++i) {
        dpbPictures[i] = {VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
        dpbPictures[i].codedExtent = coded_;
        dpbPictures[i].imageViewBinding = dpbView_[i];
    }
    const uint32_t poc = frameInGop_;
    // Each codec's account of this picture and of its reference.
    StdVideoEncodeH264ReferenceInfo ref264{}, setup264{};
    StdVideoEncodeH265ReferenceInfo ref265{}, setup265{};
    StdVideoEncodeAV1ReferenceInfo ref1{}, setup1{};
    VkVideoEncodeH264DpbSlotInfoKHR refSlot264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR},
        setupSlot264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_DPB_SLOT_INFO_KHR};
    VkVideoEncodeH265DpbSlotInfoKHR refSlot265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR},
        setupSlot265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_DPB_SLOT_INFO_KHR};
    VkVideoEncodeAV1DpbSlotInfoKHR refSlot1{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR},
        setupSlot1{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_DPB_SLOT_INFO_KHR};
    // (the last picture: one frame back, P unless it was the key frame)
    const bool refWasKey = poc == 1;
    ref264.primary_pic_type = refWasKey ? STD_VIDEO_H264_PICTURE_TYPE_IDR : STD_VIDEO_H264_PICTURE_TYPE_P;
    ref264.FrameNum = (poc - 1) % 256;
    ref264.PicOrderCnt = int32_t(2 * (poc - 1));
    setup264.primary_pic_type = key ? STD_VIDEO_H264_PICTURE_TYPE_IDR : STD_VIDEO_H264_PICTURE_TYPE_P;
    setup264.FrameNum = poc % 256;
    setup264.PicOrderCnt = int32_t(2 * poc);
    ref265.pic_type = refWasKey ? STD_VIDEO_H265_PICTURE_TYPE_IDR : STD_VIDEO_H265_PICTURE_TYPE_P;
    ref265.PicOrderCntVal = int32_t(poc - 1);
    setup265.pic_type = key ? STD_VIDEO_H265_PICTURE_TYPE_IDR : STD_VIDEO_H265_PICTURE_TYPE_P;
    setup265.PicOrderCntVal = int32_t(poc);
    ref1.frame_type = refWasKey ? STD_VIDEO_AV1_FRAME_TYPE_KEY : STD_VIDEO_AV1_FRAME_TYPE_INTER;
    ref1.OrderHint = uint8_t((poc - 1) & 0x7F);
    setup1.frame_type = key ? STD_VIDEO_AV1_FRAME_TYPE_KEY : STD_VIDEO_AV1_FRAME_TYPE_INTER;
    setup1.OrderHint = uint8_t(poc & 0x7F);
    refSlot264.pStdReferenceInfo = &ref264;
    setupSlot264.pStdReferenceInfo = &setup264;
    refSlot265.pStdReferenceInfo = &ref265;
    setupSlot265.pStdReferenceInfo = &setup265;
    refSlot1.pStdReferenceInfo = &ref1;
    setupSlot1.pStdReferenceInfo = &setup1;
    const void* refChain = codec == VideoCodec::H264 ? static_cast<const void*>(&refSlot264)
                         : codec == VideoCodec::H265 ? static_cast<const void*>(&refSlot265)
                                                     : static_cast<const void*>(&refSlot1);
    const void* setupChain = codec == VideoCodec::H264 ? static_cast<const void*>(&setupSlot264)
                           : codec == VideoCodec::H265 ? static_cast<const void*>(&setupSlot265)
                                                       : static_cast<const void*>(&setupSlot1);

    VkVideoReferenceSlotInfoKHR refSlot{VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR};
    refSlot.pNext = refChain;
    refSlot.slotIndex = ref;
    refSlot.pPictureResource = &dpbPictures[ref];
    VkVideoReferenceSlotInfoKHR setupSlot{VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR};
    setupSlot.pNext = setupChain;
    setupSlot.slotIndex = cur;
    setupSlot.pPictureResource = &dpbPictures[cur];
    // Bound for this scope: the reference (active) and the picture about to be set up (-1: not yet).
    VkVideoReferenceSlotInfoKHR bound[2] = {refSlot, setupSlot};
    bound[0].pNext = bound[1].pNext = nullptr;
    bound[1].slotIndex = -1;
    uint32_t boundCount = 0;
    VkVideoReferenceSlotInfoKHR* boundSlots = bound;
    if (key) {
        boundSlots = &bound[1];
        boundCount = 1;
    } else {
        boundCount = 2;
    }

    RateControl rate(config_, rateControlModes_, maxBitrate_);
    if (!started_) {
        // A fresh start, in a scope of its own: reset, then the rate control and the quality level.
        VkVideoBeginCodingInfoKHR first{VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR};
        first.videoSession = session_;
        first.videoSessionParameters = parameters_;
        vkCmdBeginVideoCodingKHR(cmd, &first);
        VkVideoCodingControlInfoKHR reset{VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR};
        reset.flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR;
        vkCmdControlVideoCodingKHR(cmd, &reset);
        // The quality level first (changing it may put the rate control back to its defaults), then the
        // rate control.
        VkVideoEncodeQualityLevelInfoKHR quality{VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUALITY_LEVEL_INFO_KHR};
        quality.qualityLevel = config_.qualityLevel;
        VkVideoCodingControlInfoKHR qualityControl{VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR};
        qualityControl.pNext = &quality;
        qualityControl.flags = VK_VIDEO_CODING_CONTROL_ENCODE_QUALITY_LEVEL_BIT_KHR;
        vkCmdControlVideoCodingKHR(cmd, &qualityControl);
        VkVideoCodingControlInfoKHR control{VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR};
        control.pNext = &rate.info;
        control.flags = VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR;
        vkCmdControlVideoCodingKHR(cmd, &control);
        VkVideoEndCodingInfoKHR firstEnd{VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR};
        vkCmdEndVideoCodingKHR(cmd, &firstEnd);
        started_ = true;
    }
    VkVideoBeginCodingInfoKHR begin{VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR};
    begin.pNext = &rate.info; // (the state as set: given each time)
    begin.videoSession = session_;
    begin.videoSessionParameters = parameters_;
    begin.referenceSlotCount = boundCount;
    begin.pReferenceSlots = boundSlots;
    vkCmdBeginVideoCodingKHR(cmd, &begin);

    // The picture, as the codec says it.
    const bool constantQp = rate.info.rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
    // H.264
    StdVideoEncodeH264SliceHeader slice264{};
    slice264.slice_type = key ? STD_VIDEO_H264_SLICE_TYPE_I : STD_VIDEO_H264_SLICE_TYPE_P;
    VkVideoEncodeH264NaluSliceInfoKHR nalu264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_NALU_SLICE_INFO_KHR};
    nalu264.constantQp = constantQp ? int32_t(std::min(config_.qp, 51u)) : 0;
    nalu264.pStdSliceHeader = &slice264;
    StdVideoEncodeH264ReferenceListsInfo lists264{};
    std::memset(lists264.RefPicList0, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists264.RefPicList0));
    std::memset(lists264.RefPicList1, STD_VIDEO_H264_NO_REFERENCE_PICTURE, sizeof(lists264.RefPicList1));
    if (!key) lists264.RefPicList0[0] = uint8_t(ref);
    StdVideoEncodeH264PictureInfo pic264{};
    pic264.flags.IdrPicFlag = key ? 1 : 0;
    pic264.flags.is_reference = 1;
    pic264.idr_pic_id = uint16_t(idrCount_ & 0xFFFF);
    pic264.primary_pic_type = setup264.primary_pic_type;
    pic264.frame_num = setup264.FrameNum;
    pic264.PicOrderCnt = setup264.PicOrderCnt;
    pic264.pRefLists = &lists264;
    VkVideoEncodeH264PictureInfoKHR info264{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_PICTURE_INFO_KHR};
    info264.naluSliceEntryCount = 1;
    info264.pNaluSliceEntries = &nalu264;
    info264.pStdPictureInfo = &pic264;
    // H.265
    StdVideoEncodeH265SliceSegmentHeader slice265{};
    slice265.flags.first_slice_segment_in_pic_flag = 1;
    slice265.flags.slice_sao_luma_flag = slice265.flags.slice_sao_chroma_flag = 1;
    slice265.flags.slice_loop_filter_across_slices_enabled_flag = 1;
    slice265.slice_type = key ? STD_VIDEO_H265_SLICE_TYPE_I : STD_VIDEO_H265_SLICE_TYPE_P;
    slice265.MaxNumMergeCand = 5;
    VkVideoEncodeH265NaluSliceSegmentInfoKHR nalu265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_NALU_SLICE_SEGMENT_INFO_KHR};
    nalu265.constantQp = constantQp ? int32_t(std::min(config_.qp, 51u)) : 0;
    nalu265.pStdSliceSegmentHeader = &slice265;
    StdVideoH265ShortTermRefPicSet rps265{};
    if (!key) {
        rps265.num_negative_pics = 1;
        rps265.used_by_curr_pic_s0_flag = 1;
    }
    StdVideoEncodeH265ReferenceListsInfo lists265{};
    std::memset(lists265.RefPicList0, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists265.RefPicList0));
    std::memset(lists265.RefPicList1, STD_VIDEO_H265_NO_REFERENCE_PICTURE, sizeof(lists265.RefPicList1));
    if (!key) lists265.RefPicList0[0] = uint8_t(ref);
    StdVideoEncodeH265PictureInfo pic265{};
    pic265.flags.is_reference = 1;
    pic265.flags.IrapPicFlag = key ? 1 : 0;
    pic265.flags.pic_output_flag = 1;
    pic265.pic_type = setup265.pic_type;
    pic265.PicOrderCntVal = setup265.PicOrderCntVal;
    pic265.pRefLists = &lists265;
    pic265.pShortTermRefPicSet = &rps265;
    VkVideoEncodeH265PictureInfoKHR info265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_PICTURE_INFO_KHR};
    info265.naluSliceSegmentEntryCount = 1;
    info265.pNaluSliceSegmentEntries = &nalu265;
    info265.pStdPictureInfo = &pic265;
    // AV1
    StdVideoAV1Quantization quant1{};
    StdVideoEncodeAV1PictureInfo pic1{};
    pic1.flags.show_frame = 1;
    pic1.flags.showable_frame = key ? 0 : 1;
    pic1.flags.error_resilient_mode = key ? 1 : 0;
    pic1.flags.render_and_frame_size_different = (coded_.width != config_.width || coded_.height != config_.height) ? 1 : 0;
    pic1.frame_type = setup1.frame_type;
    pic1.order_hint = setup1.OrderHint;
    pic1.primary_ref_frame = key ? STD_VIDEO_AV1_PRIMARY_REF_NONE : 0;
    pic1.refresh_frame_flags = key ? 0xFF : 0x01; // (slot 0: always the last picture)
    pic1.render_width_minus_1 = uint16_t(config_.width - 1);
    pic1.render_height_minus_1 = uint16_t(config_.height - 1);
    pic1.interpolation_filter = STD_VIDEO_AV1_INTERPOLATION_FILTER_EIGHTTAP;
    pic1.TxMode = STD_VIDEO_AV1_TX_MODE_SELECT;
    for (int i = 0; i < STD_VIDEO_AV1_NUM_REF_FRAMES; ++i) pic1.ref_order_hint[i] = av1Hint_[i];
    for (int i = 0; i < STD_VIDEO_AV1_REFS_PER_FRAME; ++i) pic1.ref_frame_idx[i] = 0;
    pic1.pQuantization = &quant1;
    VkVideoEncodeAV1PictureInfoKHR info1{VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_PICTURE_INFO_KHR};
    info1.predictionMode = key ? VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_INTRA_ONLY_KHR : VK_VIDEO_ENCODE_AV1_PREDICTION_MODE_SINGLE_REFERENCE_KHR;
    info1.rateControlGroup = key ? VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_INTRA_KHR : VK_VIDEO_ENCODE_AV1_RATE_CONTROL_GROUP_PREDICTIVE_KHR;
    info1.constantQIndex = constantQp ? std::min(config_.qp, 255u) : 0;
    info1.pStdPictureInfo = &pic1;
    for (int i = 0; i < VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR; ++i) info1.referenceNameSlotIndices[i] = -1;
    if (!key) {
        // LAST_FRAME (or the first reference name the driver takes alone).
        int name = 0;
        while (name < VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR && !(av1NameMask_ & (1u << name))) ++name;
        info1.referenceNameSlotIndices[name < VK_MAX_VIDEO_AV1_REFERENCES_PER_FRAME_KHR ? name : 0] = ref;
    }

    VkVideoEncodeInfoKHR encode{VK_STRUCTURE_TYPE_VIDEO_ENCODE_INFO_KHR};
    encode.pNext = codec == VideoCodec::H264 ? static_cast<const void*>(&info264)
                 : codec == VideoCodec::H265 ? static_cast<const void*>(&info265)
                                             : static_cast<const void*>(&info1);
    encode.dstBuffer = slot.bitstream.buffer;
    encode.dstBufferOffset = 0;
    encode.dstBufferRange = bitstreamSize_;
    encode.srcPictureResource = {VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
    encode.srcPictureResource.codedExtent = coded_;
    encode.srcPictureResource.imageViewBinding = slot.pictureView;
    encode.pSetupReferenceSlot = &setupSlot;
    encode.referenceSlotCount = key ? 0 : 1;
    encode.pReferenceSlots = key ? nullptr : &refSlot;
    vkCmdBeginQuery(cmd, queries_, index, 0);
    vkCmdEncodeVideoKHR(cmd, &encode);
    vkCmdEndQuery(cmd, queries_, index);
    VkVideoEndCodingInfoKHR end{VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR};
    vkCmdEndVideoCodingKHR(cmd, &end);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_VIDEO_ENCODE_BIT_KHR, VK_ACCESS_2_VIDEO_ENCODE_WRITE_BIT_KHR, VK_PIPELINE_STAGE_2_HOST_BIT,
                  VK_ACCESS_2_HOST_READ_BIT);

    // The stream's state for the next picture.
    current_ = cur;
    if (key) {
        ++idrCount_;
        for (uint8_t& hint : av1Hint_) hint = setup1.OrderHint;
    } else {
        av1Hint_[0] = setup1.OrderHint;
    }
}
