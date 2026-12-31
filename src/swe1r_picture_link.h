#pragma once

#include "gpu.h"
#include "swe1r_picture.h"

#include <string>

namespace swe1r {

// EP1ReTraced's frames into the game (swe1r_picture.h): the EP1ReTraced ddraw.dll's shared textures,
// opened here as Vulkan images; each frame is copied into a free one, which the DLL then
// draws under the game's own.
class PictureLink {
public:
    PictureLink() = default;
    PictureLink(const PictureLink&) = delete;
    PictureLink& operator=(const PictureLink&) = delete;
    ~PictureLink() { shutdown(); }

    // Every frame: opens the game's textures once it has made them (again after it changed
    // their size), hands finished copies over and says EP1ReTraced is alive.
    void poll(Gpu& gpu);
    // The game's textures are open: what size they are (EP1ReTraced renders at that size).
    bool ready() const { return generation_ != 0; }
    VkExtent2D extent() const { return extent_; }
    // The game whose textures were open has quit (or the one given here, from the start).
    bool gameExited() const;
    void watchGame(uint32_t processId);
    // Why EP1ReTraced cannot work inside this game (empty: it can): another version of the DLL, no shared
    // textures on this GPU's driver, the textures failing to open again and again.
    const std::string& unusable() const { return unusable_; }
    // EP1ReTraced's pictures are being taken by the game (within the last second). Taken, not shown: the
    // game shows them only once its world is left out, which EP1ReTraced asks only while they flow.
    bool flowing() const;
    // The block itself (null until the game has made it): EP1ReTraced's menu's input from the game.
    const Swe1rPicture* block() const { return block_; }
    // How much of the picture (0..1 of its width, from the right, or the left: gameLeft) the game
    // shows as it draws without EP1ReTraced, to compare (0 = none); the line between (picture pixels).
    void setGameSide(float share, bool gameLeft, uint32_t dividerPixels) {
        if (!block_) return;
        block_->gameSide = uint32_t(share <= 0.0f ? 0.0f : share >= 1.0f ? 10000.0f : share * 10000.0f + 0.5f);
        block_->gameSideLeft = gameLeft ? 1u : 0u;
        block_->dividerPixels = dividerPixels;
    }
    // The menu was closed here (its close button): the game closes it too.
    // HDR inside the game: the game's window is on a display in HDR; EP1ReTraced asks for it (every
    // frame) with the display's paper white and peak; the pictures are then float (hdr()).
    bool hdrAvailable() const { return block_ && block_->hdrAvailable != 0; }
    void setHdr(bool want, float paperWhiteNits, float peakNits) {
        if (!block_) return;
        block_->hdrWanted = want ? 1u : 0u;
        block_->paperWhiteNits = paperWhiteNits;
        block_->peakNits = peakNits;
    }
    bool hdr() const { return ready() && colorFormat_ == 10u; }
    // Vsync for the game's frames (the DLL presents them).
    void setVsync(bool on) {
        if (block_) block_->vsyncOff = on ? 0u : 1u;
    }
    // How the game keeps up with EP1ReTraced (Swe1rPicture::waitForPicture): 0 never waits, 1 waits for
    // the picture of its frame before, 2 in step (each frame over the picture of that very frame).
    void setGamePace(int pace) {
        if (block_) block_->waitForPicture = uint32_t(pace < 0 ? 0 : pace > 2 ? 2 : pace);
    }
    // Another block than the game's (a recording's player names its own).
    void setName(const std::string& name) { name_ = name; }
    // The recording's frame the next pictures are of (Swe1rCaptureFrame::index + 1; 0 = none).
    void setPictureFrame(uint32_t frame) { pictureFrame_ = frame; }
    // A page or folder about to open: allowed in front of the game (requestDone() once it is).
    void requestFront() {
        if (block_) block_->menuRequest = 3;
    }
    bool requestDone() const { return !block_ || block_->menuRequest == 0; }
    void requestMenu(bool open) {
        if (block_) block_->menuRequest = open ? 2 : 1;
    }
    // The game has not taken the last picture yet: EP1ReTraced need not make another (it paces
    // itself to the game, one frame ahead at most).
    bool waitingForGame() const;
    // A copy into the game's textures still on the GPU.
    bool copying() const {
        for (const Slot& slot : slots_)
            if (slot.writing) return true;
        return false;
    }
    // A frame for the game: its colour (display-encoded) and depth (d in 0..1, 1 = sky; the view
    // depth in game units is near * a / (a - d) / scale), VK_IMAGE_LAYOUT_GENERAL, written by
    // earlier submissions on the queue. No depth: nothing of the game's is hidden.
    struct Picture {
        VkImage color = VK_NULL_HANDLE;
        VkExtent2D colorExtent{};
        VkImage depth = VK_NULL_HANDLE;
        VkExtent2D depthExtent{};
        float depthParams[4]{}; // a, near, scale (scene units per game unit), 0
        VkImage overlay = VK_NULL_HANDLE; // the UI (premultiplied RGBA8), drawn over everything
        VkExtent2D overlayExtent{};
    };
    // Copies it into a free texture pair, scaled to their size; nothing when none is free.
    // Submitted on its own after the frame, so call it after the renderer's submit.
    void publish(Gpu& gpu, const Picture& picture);
    // The same with a plain colour (a test of the hand-over without the renderer).
    void publishColor(Gpu& gpu, const float rgba[4]);
    // EP1ReTraced shows the game's frames in its own window (Swe1rPicture::tracerPresents): the game then
    // presents nothing, and hands each frame over as soon as it is drawn.
    void setTracerPresents(bool on) {
        if (block_) block_->tracerPresents = on ? 1u : 0u;
    }
    // Recording inside the game: asks the game for its frames as it shows them (while on); both: its
    // own picture too, as frames of kind 1 (Swe1rPicture::captureBoth).
    void setCaptureWanted(bool on, bool both = false) {
        if (!block_) return;
        block_->captureBoth = on && both ? 1u : 0u;
        block_->captureWanted = on ? 1u : 0u;
    }
    // The newest frame of a kind (0 EP1ReTraced's picture or as shown, 1 the game's own) the game showed
    // since the last one of it taken (image null: none), shared with the game
    // (VK_IMAGE_LAYOUT_GENERAL, its queue family to take from: external); time: when the game
    // showed it (microseconds). Given back with releaseCapture (all those taken) once the commands
    // reading them are submitted.
    struct Captured {
        VkImage image = VK_NULL_HANDLE;
        VkExtent2D extent{};
        bool hdr = false;       // float, sRGB-encoded with 1 = paper white
        float paperWhite = 200.0f, peakNits = 1000.0f;
        int64_t timeUs = 0;
        // EP1ReTraced's picture the game drew it over (a copy of ours, the same size and encoding), when
        // still kept: where the two differ the game drew (its HUD).
        VkImage under = VK_NULL_HANDLE;
    };
    Captured takeCapture(int kind = 0);
    void releaseCapture(Gpu& gpu);
    VkExtent2D captureExtent() const { return extent_; }
    void shutdown();

private:
    struct Slot {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImage depthImage = VK_NULL_HANDLE;
        VkDeviceMemory depthMemory = VK_NULL_HANDLE;
        VkImage overlayImage = VK_NULL_HANDLE;
        VkDeviceMemory overlayMemory = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool writing = false; // our copy is on the GPU
        int kept = -1;        // its picture's copy of ours (kept_)
        uint32_t frame = 0;   // the recording's frame it is of (setPictureFrame)
    };
    // The game's frames as shown (recordings, EP1ReTraced showing them).
    struct CaptureSlot {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE; // signalled once what read it is done
        bool reading = false;
    };
    bool open(Gpu& gpu);
    // One of the game's textures (an NT handle of ours, closed here) as an image.
    bool importTexture(void* handle, VkFormat format, VkExtent2D extent, VkImage& image, VkDeviceMemory& memory,
                       VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    void close();
    // A slot to write: FREE, else the oldest READY; -1 when there is none.
    int takeSlot();
    template <typename Record> void submit(Gpu& gpu, Record record);

    VkDevice device_ = VK_NULL_HANDLE;
    void* mapping_ = nullptr;
    Swe1rPicture* block_ = nullptr;
    uint64_t nextOpenMs_ = 0;
    uint32_t generation_ = 0; // of the textures open (0 = none)
    uint32_t gameProcess_ = 0; // whose they are (the game started again: new ones)
    void* gameHandle_ = nullptr;   // the block's game process, to see it quit
    uint32_t watchedProcess_ = 0; // its id
    VkExtent2D extent_{};
    VkCommandPool pool_ = VK_NULL_HANDLE;
    Slot slots_[SWE1R_PICTURE_SLOTS];
    CaptureSlot captures_[SWE1R_CAPTURE_SLOTS];
    uint32_t sequence_ = 0;
    // Copies of the last pictures handed over, with their sequence (0 = not handed over): to find the
    // one a captured frame was drawn over (Swe1rPicture::captureUnder).
    static constexpr int Kept = 6;
    Gpu* gpu_ = nullptr;
    Image kept_[Kept];
    uint32_t keptSequence_[Kept] = {};
    int keptNext_ = 0;
    int lastReady_ = -1; // the slot of the last picture made READY
    bool loggedFirst_ = false;
    std::string name_ = SWE1R_PICTURE_NAME;
    uint32_t pictureFrame_ = 0;
    uint32_t colorFormat_ = 0; // the open pictures' (Swe1rPicture::colorFormat)
    uint32_t captureSequence_[2] = {}; // the last frame taken, of each kind
    std::string unusable_;
    int openFailures_ = 0;
    uint64_t takenAtMs_ = 0;
    uint32_t takenSequence_ = 0; // the picture the game was last seen taking
    int captureTaken_[2] = {-1, -1}; // their slots, until released
};

} // namespace swe1r
