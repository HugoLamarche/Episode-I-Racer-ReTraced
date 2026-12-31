#pragma once

#include "swe1r_bridge.h"

#include <memory>
#include <vector>

namespace swe1r {

// The running game's state, from the bridge the EP1ReTraced probe fills inside it (swe1r_bridge.h).
class GameLink {
public:
    GameLink();
    ~GameLink();
    GameLink(const GameLink&) = delete;
    GameLink& operator=(const GameLink&) = delete;

    // Takes a consistent copy of the latest state (opening the shared memory once the game has
    // created it). True when the game has drawn a new frame since the last call.
    bool poll();
    // Instead of the game: a recording's state (swe1r::Replay), live while it plays. True when its
    // frame is a new one.
    bool feed(const Swe1rBridge& state);
    // The game is there and drawing (a new frame within the last second).
    bool live() const { return live_; }
    const Swe1rBridge& state() const { return *copy_; }
    // The game's frame counter now, without taking a copy (0 = no game): a new frame is there when
    // it differs from state().frame.
    uint32_t latestFrame() const { return view_ ? view_->frame : 0u; }
    // Asks the game to leave out the track and the pods (EP1ReTraced draws them) or to draw them again;
    // call every frame (the request lapses after a second).
    void setReplaceWorld(bool replace);
    // How much of each of the game's two suns EP1ReTraced's track covers (0..64, -1 = not known); every frame.
    void setSunCover(int first, int second);
    // Tells the game it is played from EP1ReTraced's window (same: every frame).
    void setPlayHere(bool here);
    // Holds the game's input (EP1ReTraced flies about; same: every frame).
    void setHoldGameInput(bool hold);
    // The models EP1ReTraced draws from the game's mesh group list (bit id % 32 of word id / 32): the
    // game leaves them out while EP1ReTraced replaces its world (same: every frame).
    void setDrawnModels(const uint32_t mask[SWE1R_BRIDGE_MODEL_MASK_WORDS]);
    // Mesh groups of those models the game draws all the same (effects); when they change.
    void setKeptGroups(const std::vector<Swe1rBridgeGroup>& groups);
    // Asks for the game's finished frames (EP1ReTraced shows them; same: every frame).
    void setWantFrames(bool want);
    // Where EP1ReTraced shows the picture (screen, physical pixels), for the game's cursor.
    void setPictureArea(int x, int y, int width, int height);
    // EP1ReTraced's window, which the game gives the focus back to.
    void setWindow(uintptr_t window);
    // The game's latest frame as RGBA8 (sRGB), when a new one came since the last call.
    bool latestFrame(std::vector<uint32_t>& rgba, uint32_t& width, uint32_t& height);

private:
    void* mapping_ = nullptr;
    Swe1rBridge* view_ = nullptr;
    void* frameMapping_ = nullptr;
    const Swe1rFrame* frameView_ = nullptr;
    uint32_t lastGameFrame_ = 0;
    std::unique_ptr<Swe1rBridge> copy_;
    std::unique_ptr<Swe1rBridge> scratch_; // a copy being taken
    uint32_t lastFrame_ = 0;
    uint64_t lastNewFrameMs_ = 0, nextOpenMs_ = 0;
    bool live_ = false;
};

} // namespace swe1r
