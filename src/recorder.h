#pragma once

#include "audio_capture.h"
#include "gpu.h"
#include "mp4_writer.h"
#include "video_encoder.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// Video recordings (Videos\EP1ReTraced\*.mp4): the final picture before EP1ReTraced's own UI (on its own:
// the frame without the menu; inside the game: the game's frame with its HUD over EP1ReTraced's
// picture, before EP1ReTraced's overlay), scaled to the recording's size, turned into Y'CbCr on the GPU,
// encoded by VideoEncoder, written by Mp4Writer, with the game's sound (AudioCapture) inside the game.
class Recorder {
public:
    struct Settings {
        VideoCodec codec = VideoCodec::H265;
        bool chroma444 = false;
        int height = 0;               // 0: the output's size, else this height (the output's shape)
        uint32_t fps = 60;
        bool variableRate = false;    // each frame at its own time (up to fps), else exactly fps (frames repeated
                                      // or left out)
        bool lockTime = true;         // fixed rate on its own: each frame 1/fps of time (smooth; the view slows
                                      // down when EP1ReTraced cannot keep up)
        float bitrateMbps = 50.0f;
        bool gameAudio = true;
        bool withOriginal = false;    // inside the game: the game's own picture too, a second file (<name>_original.mp4)
        // Advanced.
        VideoEncoder::Config::Rate rate = VideoEncoder::Config::Rate::VBR;
        float maxBitrateMbps = 80.0f; // VBR's peak
        uint32_t qp = 20;             // constant QP (AV1: its q index, 0..255)
        float keyFrameSeconds = 2.0f;
        uint32_t qualityLevel = 0;
        VideoEncoder::Config::Tuning tuning = VideoEncoder::Config::Tuning::HighQuality;
        uint32_t bufferMs = 1000;
        uint32_t audioBitrate = 192000;
    };
    // What a frame holds (its encoding): 0 SDR (sRGB-encoded BT.709), 1 HDR10 (PQ BT.2020), 2 the
    // game's HDR picture (sRGB-encoded, 1 = paper white).
    struct Source {
        VkImage image = VK_NULL_HANDLE;
        VkExtent2D extent{};
        int mode = 0;
        float paperWhite = 200.0f, peakNits = 1000.0f;
        bool external = false; // shared with another process (the game's texture): taken and given back
    };

    // encoder: which of the GPU's (Gpu::encodeQueues), for two recordings at once.
    bool init(Gpu& gpu, const std::string& shaderDir, uint32_t encoder = 0);
    void shutdown();
    static std::filesystem::path folder();

    // Starts a recording of frames like source's; gameProcess: whose sound (0: none); path: the file
    // (empty: a new name in folder(); taken, _2, _3...).
    bool start(const Settings& settings, const Source& source, uint32_t gameProcess,
               const std::filesystem::path& path = {});
    void stop();
    bool recording() const { return recording_; }
    // A frame (at its time: microseconds, any clock); records it on the graphics queue after what is
    // already submitted there. Stops the recording if its kind changed (HDR on or off).
    void frame(const Source& source, int64_t timeUs);
    // Now and then: the encoded frames and the sound into the file.
    void poll();

    // For the menu.
    double seconds() const;
    uint64_t bytes() const { return writer_.bytes(); }
    uint64_t frames() const { return framesEncoded_; }
    uint64_t dropped() const { return framesDropped_; }
    const std::filesystem::path& path() const { return path_; }
    const std::string& message() const { return message_; } // the last error or "saved ..."
    VkExtent2D size() const { return size_; }
    bool hdr() const { return hdr_; }
    bool hasAudio() const { return audio_.running() && !audio_.failed(); }

private:
    void encodeOne(const Source& source, int64_t timeUs);
    void writePackets();

    Gpu* gpu_ = nullptr;
    uint32_t encodeQueue_ = 0;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline8_ = VK_NULL_HANDLE, pipeline10_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    VkDescriptorSet sets_[VideoEncoder::Slots]{};
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmds_[VideoEncoder::Slots]{};
    Image scaled_; // the frame at the recording's size

    VideoEncoder encoder_;
    Mp4Writer writer_;
    AudioCapture audio_;
    std::vector<VideoEncoder::Packet> packets_;
    std::vector<std::vector<uint8_t>> audioFrames_;
    Settings settings_;
    bool recording_ = false, hdr_ = false;
    int mode_ = 0;
    VkExtent2D size_{};
    std::filesystem::path path_;
    std::string message_;
    int64_t firstUs_ = -1, nextUs_ = 0, lastUs_ = 0;
    uint64_t frameIndex_ = 0, framesEncoded_ = 0, framesDropped_ = 0;
    int64_t startQpc_ = 0;
};
