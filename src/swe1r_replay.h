#pragma once

#include "swe1r_bridge.h"
#include "swe1r_capture.h"
#include "swe1r_picture.h"

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace swe1r {

// A recording made in the game (swe1r_capture.h) played again: the bridge and the picture block's
// input as they were at any of its frames.
class Replay {
public:
    struct Tag {
        uint32_t frame;
        bool manual;
        std::string name;
    };

    Replay();
    ~Replay();
    Replay(const Replay&) = delete;
    Replay& operator=(const Replay&) = delete;

    bool open(const std::string& path, std::string& error);
    const Swe1rCaptureHeader& header() const { return header_; }
    size_t frameCount() const { return frames_.size(); }
    const std::vector<Tag>& tags() const { return tags_; }
    // A frame by its position: "N" or "frame:N", a tag's name ("mark3"; "race-start#2" its second
    // time; a name ending in ':' any tag it begins: "race:#2"), either followed by "+N" or "-N"
    // frames. -1 when there is none.
    long long find(const std::string& position) const;
    // The frame its photo session began at, when the frame is in one (photo mode's flying is
    // played from there), else the frame itself.
    size_t sessionStart(size_t index) const;

    // The state at a frame: stepping forward from the current one, else from the key frame before.
    bool go(size_t index);
    // The list's frame that is the recording's frame `recorded` (Swe1rCaptureFrame::index), or the
    // next one there is (frames dropped while recording).
    size_t indexOf(uint32_t recorded) const;
    size_t index() const { return index_; }
    const Swe1rCaptureFrame& frame(size_t index) const { return frames_[index].frame; }
    double time(size_t index) const { return frames_[index].frame.time; }
    const Swe1rBridge& bridge() const { return *bridge_; }
    // Photo mode's camera at a time (seconds; between the recorded ones, `smooth` seconds either side
    // evened out), as Swe1rPicture::photoCamera; false when the recording has none.
    bool camera(double time, double smooth, float out[7]) const;
    bool hasCamera() const { return !cameras_.empty(); }
    // The picture block's input at the current frame (photo mode, its keys and mouse); EP1ReTraced's
    // menu never open (it is not played again).
    const Swe1rPicture& block() const { return *block_; }

private:
    struct Entry {
        Swe1rCaptureFrame frame;
        long long keys;   // where its key events are in the file
        long long packed; // and its bridge
    };
    bool apply(size_t index); // one frame over the state before it
    // The game's fog as the drawing recorded with a frame (or the last before it) had it, into the block.
    void applyFog(uint32_t recorded);
    struct Gfx {
        uint32_t frame;
        long long data;
        uint32_t rawSize, packedSize;
        int state = 0; // 0 not read yet, 1 fog found, -1 none
        uint32_t fogColor = 0;
        float fogStart = 0.0f, fogEnd = 0.0f;
    };
    std::vector<Gfx> gfx_; // the recorded drawing (version 2), in order

    FILE* file_ = nullptr;
    void* decompressor_ = nullptr;
    Swe1rCaptureHeader header_{};
    std::vector<Entry> frames_;
    std::vector<Tag> tags_;
    std::vector<Swe1rCaptureCamera> cameras_;
    std::unique_ptr<Swe1rBridge> bridge_;
    std::unique_ptr<Swe1rPicture> block_;
    std::vector<uint8_t> packed_, delta_;
    size_t index_ = SIZE_MAX;
};

} // namespace swe1r
