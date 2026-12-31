#include "swe1r_link.h"

#include <windows.h>

#include <cstring>

namespace swe1r {

GameLink::GameLink() : copy_(std::make_unique<Swe1rBridge>()), scratch_(std::make_unique<Swe1rBridge>()) {
    std::memset(copy_.get(), 0, sizeof(Swe1rBridge));
}

GameLink::~GameLink() {
    setReplaceWorld(false);
    setPlayHere(false);
    setHoldGameInput(false);
    setWantFrames(false);
    if (frameView_) UnmapViewOfFile(frameView_);
    if (frameMapping_) CloseHandle(frameMapping_);
    if (view_) UnmapViewOfFile(view_);
    if (mapping_) CloseHandle(mapping_);
}

void GameLink::setReplaceWorld(bool replace) {
    // Only EP1ReTraced writes this field: no need for the sequence.
    if (view_) reinterpret_cast<volatile uint32_t&>(view_->replaceWorld) = replace ? uint32_t(GetTickCount64()) | 1u : 0u;
}

void GameLink::setSunCover(int first, int second) {
    if (!view_) return;
    reinterpret_cast<volatile int32_t&>(view_->sunCover[0]) = first;
    reinterpret_cast<volatile int32_t&>(view_->sunCover[1]) = second;
    reinterpret_cast<volatile uint32_t&>(view_->sunCoverBeat) = uint32_t(GetTickCount64()) | 1u;
}

void GameLink::setPlayHere(bool here) {
    if (view_) reinterpret_cast<volatile uint32_t&>(view_->playFromTracer) = here ? uint32_t(GetTickCount64()) | 1u : 0u;
}

void GameLink::setDrawnModels(const uint32_t mask[SWE1R_BRIDGE_MODEL_MASK_WORDS]) {
    if (!view_) return;
    for (int i = 0; i < SWE1R_BRIDGE_MODEL_MASK_WORDS; ++i) reinterpret_cast<volatile uint32_t&>(view_->drawnModels[i]) = mask[i];
}

void GameLink::setKeptGroups(const std::vector<Swe1rBridgeGroup>& groups) {
    if (!view_) return;
    const uint32_t count = uint32_t(std::min<size_t>(groups.size(), SWE1R_BRIDGE_MAX_KEPT));
    reinterpret_cast<volatile uint32_t&>(view_->keptCount) = 0; // none while they change
    MemoryBarrier();
    for (uint32_t i = 0; i < count; ++i) view_->kept[i] = groups[i];
    MemoryBarrier();
    reinterpret_cast<volatile uint32_t&>(view_->keptCount) = count;
}

void GameLink::setHoldGameInput(bool hold) {
    if (view_) reinterpret_cast<volatile uint32_t&>(view_->gameInputHeld) = hold ? uint32_t(GetTickCount64()) | 1u : 0u;
}

void GameLink::setPictureArea(int x, int y, int width, int height) {
    if (!view_) return;
    volatile int32_t* area = view_->tracerArea;
    area[0] = x, area[1] = y, area[2] = width, area[3] = height;
}

void GameLink::setWindow(uintptr_t window) {
    if (view_) reinterpret_cast<volatile uint32_t&>(view_->tracerWindow) = uint32_t(window);
}

void GameLink::setWantFrames(bool want) {
    if (view_) reinterpret_cast<volatile uint32_t&>(view_->wantFrames) = want ? uint32_t(GetTickCount64()) | 1u : 0u;
}

bool GameLink::latestFrame(std::vector<uint32_t>& rgba, uint32_t& width, uint32_t& height) {
    if (!frameView_) {
        if (!view_) return false;
        frameMapping_ = OpenFileMappingA(FILE_MAP_READ, FALSE, SWE1R_FRAME_NAME);
        if (!frameMapping_) return false;
        frameView_ = static_cast<const Swe1rFrame*>(MapViewOfFile(frameMapping_, FILE_MAP_READ, 0, 0, sizeof(Swe1rFrame)));
        if (!frameView_) return false;
    }
    const Swe1rFrame& f = *frameView_;
    uint32_t before = f.sequence;
    if ((before & 1u) || f.frame == lastGameFrame_ || f.width == 0 || f.height == 0) return false;
    const uint32_t w = f.width, h = f.height, pitch = f.pitch, bits = f.bitsPerPixel;
    if (size_t(pitch) * h > SWE1R_FRAME_MAX_BYTES || (bits != 16 && bits != 32)) return false;
    // Each channel by its mask, scaled to 8 bits.
    auto channel = [](uint32_t pixel, uint32_t mask) -> uint32_t {
        if (!mask) return 0;
        unsigned long shift = 0, top = 0;
        _BitScanForward(&shift, mask);
        _BitScanReverse(&top, mask);
        uint32_t max = (1u << (top - shift + 1)) - 1u;
        return ((pixel & mask) >> shift) * 255u / max;
    };
    rgba.resize(size_t(w) * h);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = f.pixels + size_t(y) * pitch;
        for (uint32_t x = 0; x < w; ++x) {
            uint32_t p = bits == 16 ? uint32_t(row[x * 2] | row[x * 2 + 1] << 8) : *reinterpret_cast<const uint32_t*>(row + x * 4);
            rgba[size_t(y) * w + x] = channel(p, f.redMask) | channel(p, f.greenMask) << 8 | channel(p, f.blueMask) << 16 | 0xFF000000u;
        }
    }
    MemoryBarrier();
    if (f.sequence != before) return false; // written meanwhile: next time
    lastGameFrame_ = f.frame;
    width = w;
    height = h;
    return true;
}

bool GameLink::feed(const Swe1rBridge& state) {
    std::memcpy(copy_.get(), &state, sizeof(Swe1rBridge));
    const bool fresh = copy_->frame != lastFrame_;
    lastFrame_ = copy_->frame;
    live_ = true;
    return fresh;
}

bool GameLink::poll() {
    const uint64_t now = GetTickCount64();
    if (!view_) {
        if (now < nextOpenMs_) return false;
        nextOpenMs_ = now + 1000; // the game is not there yet: look again in a second
        mapping_ = OpenFileMappingA(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, SWE1R_BRIDGE_NAME);
        if (!mapping_) return false;
        view_ = static_cast<Swe1rBridge*>(MapViewOfFile(mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Swe1rBridge)));
        if (!view_ || view_->magic != SWE1R_BRIDGE_MAGIC || view_->version != SWE1R_BRIDGE_VERSION) {
            if (view_) UnmapViewOfFile(view_);
            CloseHandle(mapping_);
            view_ = nullptr;
            mapping_ = nullptr;
            return false;
        }
    }
    // The game writes while we copy: keep the copy only if no write began or ended meanwhile
    // (copied aside first, so a torn copy never replaces the last good one).
    bool fresh = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        uint32_t before = view_->sequence;
        if (before & 1u) {
            YieldProcessor();
            continue;
        }
        MemoryBarrier();
        std::memcpy(scratch_.get(), view_, sizeof(Swe1rBridge));
        MemoryBarrier();
        if (view_->sequence == before) {
            copy_.swap(scratch_);
            fresh = copy_->frame != lastFrame_;
            break;
        }
    }
    if (fresh) {
        lastFrame_ = copy_->frame;
        lastNewFrameMs_ = now;
    }
    live_ = now - lastNewFrameMs_ < 1000;
    return fresh;
}

} // namespace swe1r
