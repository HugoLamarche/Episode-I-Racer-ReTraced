#pragma once

#include "gpu.h"

#include <cstdint>
#include <string>
#include <vector>

// Hardware video encoding through Vulkan Video (the recordings): H.264, H.265 or AV1, 4:2:0 (or
// 4:4:4: H.264 8-bit, H.265), 8-bit BT.709 (SDR) or 10-bit BT.2020 PQ (HDR, H.265 / AV1). One session per recording: a key frame now
// and then (gopFrames), else P frames from the one before (no B frames: decode order = display
// order), variable bitrate.
//
// A frame goes in through one of its slots: the caller writes the slot's luma (R8 / R16, coded
// size) and chroma (RG8 / RG16, half size, or the coded size in 4:4:4) images on its own queue (VK_IMAGE_LAYOUT_GENERAL, 10-bit
// values in the high bits), signals the slot's semaphore, then calls encode(). collect() hands back
// the encoded frames, in order.
enum class VideoCodec { H264, H265, AV1 };

class VideoEncoder {
public:
    struct Config {
        VideoCodec codec = VideoCodec::H265;
        uint32_t width = 0, height = 0; // the picture (the coded size may be larger: cropped)
        bool hdr = false;               // 10-bit BT.2020 PQ, else 8-bit BT.709
        bool chroma444 = false;         // 4:4:4 (H.264, H.265), else 4:2:0
        uint32_t fps = 60;              // the rate control's frame rate
        // Rate control: VBR (bitrate on average, maxBitrate at most), CBR (bitrate), or a constant
        // QP (qp, the codec's scale: H.264 / H.265 0..51, AV1 its q index 0..255).
        enum class Rate { VBR, CBR, ConstantQp } rate = Rate::VBR;
        uint64_t bitrate = 50000000;    // bits per second
        uint64_t maxBitrate = 75000000; // VBR's peak
        uint32_t qp = 20;
        uint32_t bufferMs = 1000;       // the rate control's buffer (how far it may average)
        uint32_t gopFrames = 120;       // a key frame every so many
        uint32_t queue = 0;             // which of the GPU's encoders (Gpu::encodeQueues)
        uint32_t qualityLevel = 0;      // the driver's (0 = its default; higher: usually faster)
        enum class Tuning { Default, HighQuality, LowLatency, UltraLowLatency, Lossless } tuning = Tuning::HighQuality;
    };
    struct Packet {
        std::vector<uint8_t> data; // H.264 / H.265: Annex B NAL units; AV1: OBUs (no temporal delimiter)
        bool key = false;
        int64_t time = 0;          // the caller's (encode()'s)
    };
    static constexpr uint32_t Slots = 4;

    static const char* codecName(VideoCodec codec);
    // Whether the GPU encodes that (hdr: 10-bit; chroma444: 4:4:4).
    static bool available(const Gpu& gpu, VideoCodec codec, bool hdr = false, bool chroma444 = false);
    // What a recording's size should be a multiple of (AV1: its coded alignment, so that its frames
    // are the picture's size; else 2, for 4:2:0).
    static VkExtent2D sizeAlignment(const Gpu& gpu, VideoCodec codec, bool hdr = false);
    // The encoder's highest bitrate for that (bits per second; 0: not known).
    static uint64_t maxBitrate(const Gpu& gpu, VideoCodec codec, bool hdr = false, bool chroma444 = false);
    // The driver's quality levels for that (0 when it is not encoded).
    static uint32_t qualityLevels(const Gpu& gpu, VideoCodec codec, bool hdr = false, bool chroma444 = false);
    bool init(Gpu& gpu, const Config& config, std::string& error);
    void shutdown();
    bool active() const { return session_ != VK_NULL_HANDLE; }
    const Config& config() const { return config_; }
    VkExtent2D codedExtent() const { return coded_; }
    // The codec's headers: H.264 / H.265 their parameter sets (Annex B: VPS, SPS, PPS), AV1 its
    // sequence header OBU.
    const std::vector<uint8_t>& headers() const { return headers_; }

    // A free slot for the next frame (waits for the oldest one's encoding if all are busy; its frame
    // goes to collect's list): its index.
    int beginFrame(std::vector<Packet>& done);
    // Whether beginFrame would have one at once.
    bool slotFree(std::vector<Packet>& done);
    const Image& luma(int slot) const { return slots_[slot].luma; }
    const Image& chroma(int slot) const { return slots_[slot].chroma; }
    VkSemaphore ready(int slot) const { return slots_[slot].ready; }
    // Encodes the slot's frame (after its semaphore); key: a key frame now (else as the GOP says).
    void encode(int slot, int64_t time, bool key = false);
    // The frames encoded since the last call (all of them, waiting, when wait).
    void collect(std::vector<Packet>& done, bool wait);

private:
    struct Slot {
        Image luma, chroma;        // the caller's, both queues'
        VkImage picture = VK_NULL_HANDLE; // the encoder's input (2-plane 4:2:0)
        VmaAllocation pictureAllocation = nullptr;
        VkImageView pictureView = VK_NULL_HANDLE;
        Buffer bitstream;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore ready = VK_NULL_HANDLE;
        bool busy = false, key = false;
        int64_t time = 0;
        uint64_t order = 0;
    };
    bool createImages(std::string& error);
    void finish(Slot& slot, uint32_t index, std::vector<Packet>& done);
    void recordPicture(VkCommandBuffer cmd, Slot& slot, uint32_t index, bool key);

    Gpu* gpu_ = nullptr;
    Config config_;
    VkExtent2D coded_{}, images_{};
    VkExtent2D av1Alignment_{1, 1};
    VkFormat pictureFormat_ = VK_FORMAT_UNDEFINED, dpbFormat_ = VK_FORMAT_UNDEFINED;
    VkVideoSessionKHR session_ = VK_NULL_HANDLE;
    VkVideoSessionParametersKHR parameters_ = VK_NULL_HANDLE;
    std::vector<VkDeviceMemory> sessionMemory_;
    VkImage dpb_[2]{};
    VmaAllocation dpbAllocation_[2]{};
    VkImageView dpbView_[2]{};
    VkQueryPool queries_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    Slot slots_[Slots];
    std::vector<uint8_t> headers_;
    VkDeviceSize bitstreamSize_ = 0;
    uint32_t rateControlModes_ = 0;
    uint64_t maxBitrate_ = 0;
    uint32_t ctbLog2_ = 5;    // H.265
    uint32_t av1NameMask_ = 1; // AV1: the single reference names it takes
    // The stream so far.
    uint64_t submitted_ = 0, collected_ = 0;
    uint32_t frameInGop_ = 0, idrCount_ = 0;
    bool started_ = false;
    // A frame failed to encode: the next one encoded is a key frame, and the frames already on their
    // way (which refer to the lost one) are left out until it.
    bool keyNext_ = false, dropUntilKey_ = false;
    int current_ = 0;         // the DPB slot the last picture went to (the next one's reference)
    uint8_t av1Hint_[8]{};    // AV1: the order hint in each reference frame slot
};
