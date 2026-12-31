#include "swe1r_replay.h"

#include <windows.h>

#include <compressapi.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace swe1r {

Replay::Replay() : bridge_(std::make_unique<Swe1rBridge>()), block_(std::make_unique<Swe1rPicture>()) {
    std::memset(bridge_.get(), 0, sizeof(Swe1rBridge));
    std::memset(block_.get(), 0, sizeof(Swe1rPicture));
}

Replay::~Replay() {
    if (decompressor_) CloseDecompressor(static_cast<DECOMPRESSOR_HANDLE>(decompressor_));
    if (file_) std::fclose(file_);
}

bool Replay::open(const std::string& path, std::string& error) {
    if (fopen_s(&file_, path.c_str(), "rb") != 0 || !file_) {
        error = "cannot open " + path;
        return false;
    }
    if (std::fread(&header_, sizeof(header_), 1, file_) != 1 || header_.magic != SWE1R_CAPTURE_MAGIC ||
        header_.version < 1 || header_.version > SWE1R_CAPTURE_VERSION) {
        error = path + " is not a recording (or an older kind)";
        return false;
    }
    // (Version 17 is this one without the turn rates (once a list never filled) and the track's groups at its end, 18
    // without the track's groups: played with none.)
    const bool older = (header_.bridgeVersion == 17 && header_.bridgeSize == offsetof(Swe1rBridge, podTurnRates)) ||
                       (header_.bridgeVersion == 18 && header_.bridgeSize == offsetof(Swe1rBridge, trackGroupCount));
    if (!older && (header_.bridgeVersion != SWE1R_BRIDGE_VERSION || header_.bridgeSize != sizeof(Swe1rBridge))) {
        error = "recorded with bridge version " + std::to_string(header_.bridgeVersion) + ", this EP1ReTraced has " +
                std::to_string(SWE1R_BRIDGE_VERSION);
        return false;
    }
    DECOMPRESSOR_HANDLE d = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &d)) {
        error = "no decompressor";
        return false;
    }
    decompressor_ = d;
    // Every chunk's header (a recording cut short by the game ending: up to its last whole chunk).
    _fseeki64(file_, 0, SEEK_END);
    const long long end = _ftelli64(file_);
    long long at = sizeof(header_);
    while (at + long long(sizeof(Swe1rCaptureChunk)) <= end) {
        Swe1rCaptureChunk chunk{};
        _fseeki64(file_, at, SEEK_SET);
        if (std::fread(&chunk, sizeof(chunk), 1, file_) != 1) break;
        const long long payload = at + long long(sizeof(chunk));
        if (payload + chunk.size > end) break;
        if (chunk.type == SWE1R_CAPTURE_FRAME && chunk.size >= sizeof(Swe1rCaptureFrame)) {
            Entry e{};
            if (std::fread(&e.frame, sizeof(e.frame), 1, file_) != 1) break;
            e.keys = payload + long long(sizeof(e.frame));
            e.packed = e.keys + long long(e.frame.keyEvents) * 4;
            if (std::isfinite(e.frame.time) && e.frame.width <= 16384 && e.frame.height <= 16384 &&
                e.frame.bridgeSize == header_.bridgeSize && e.packed + e.frame.packedSize <= payload + chunk.size) {
                // (frames dropped while recording: the index counts on, the list does not)
                if (frames_.empty() && !(e.frame.flags & SWE1R_CAPTURE_KEYFRAME)) {
                    error = "the recording does not begin with a key frame";
                    return false;
                }
                frames_.push_back(e);
            }
        } else if (chunk.type == SWE1R_CAPTURE_GFX && chunk.size >= sizeof(Swe1rCaptureGfx)) {
            Swe1rCaptureGfx g{};
            if (std::fread(&g, sizeof(g), 1, file_) != 1) break;
            if (payload + long long(sizeof(g)) + g.packedSize <= payload + chunk.size && g.rawSize <= (256u << 20)) { // (as the DLL's player)
                Gfx e;
                e.frame = g.frame;
                e.data = payload + long long(sizeof(g));
                e.rawSize = g.rawSize;
                e.packedSize = g.packedSize;
                gfx_.push_back(e);
            }
        } else if (chunk.type == SWE1R_CAPTURE_CAMERA && chunk.size >= sizeof(Swe1rCaptureCamera)) {
            Swe1rCaptureCamera c{};
            if (std::fread(&c, sizeof(c), 1, file_) != 1) break;
            bool sane = std::isfinite(c.time) && std::isfinite(c.fov) && c.fov > 1.0f && c.fov < 179.0f;
            for (int i = 0; i < 3; ++i) sane = sane && std::isfinite(c.eye[i]) && std::isfinite(c.forward[i]);
            if (sane && (cameras_.empty() || c.time > cameras_.back().time)) cameras_.push_back(c);
        } else if (chunk.type == SWE1R_CAPTURE_TAG && chunk.size >= sizeof(Swe1rCaptureTag)) {
            Swe1rCaptureTag t{};
            if (std::fread(&t, sizeof(t), 1, file_) != 1) break;
            t.name[sizeof(t.name) - 1] = 0;
            tags_.push_back({t.frame, t.manual != 0, t.name});
        }
        at = payload + chunk.size;
    }
    if (frames_.empty()) {
        error = path + " has no frames";
        return false;
    }
    // Tags name the recording's frame index: as list positions.
    for (Tag& t : tags_) {
        auto it = std::lower_bound(frames_.begin(), frames_.end(), t.frame,
                                   [](const Entry& e, uint32_t f) { return e.frame.index < f; });
        t.frame = uint32_t(std::min<size_t>(size_t(it - frames_.begin()), frames_.size() - 1));
    }
    block_->magic = SWE1R_PICTURE_MAGIC;
    block_->version = SWE1R_PICTURE_VERSION;
    return go(0);
}

bool Replay::camera(double time, double smooth, float out[7]) const {
    if (cameras_.empty()) return false;
    double sum[7] = {}, weights = 0.0;
    const int each = smooth > 0.0 ? 12 : 0; // (places either side)
    for (int k = -each; k <= each; ++k) {
        const double x = each ? double(k) / each : 0.0, weight = std::exp(-4.5 * x * x), t = time + x * smooth;
        const auto after = std::upper_bound(cameras_.begin(), cameras_.end(), t, [](double v, const Swe1rCaptureCamera& c) { return v < c.time; });
        const Swe1rCaptureCamera& b = after == cameras_.end() ? cameras_.back() : *after;
        const Swe1rCaptureCamera& a = after == cameras_.begin() ? b : *(after - 1);
        const double u = b.time > a.time ? std::clamp((t - a.time) / (b.time - a.time), 0.0, 1.0) : 0.0;
        for (int i = 0; i < 3; ++i) {
            sum[i] += weight * (a.eye[i] + (b.eye[i] - a.eye[i]) * u);
            sum[3 + i] += weight * (a.forward[i] + (b.forward[i] - a.forward[i]) * u);
        }
        sum[6] += weight * (a.fov + (b.fov - a.fov) * u);
        weights += weight;
    }
    for (int i = 0; i < 7; ++i) out[i] = float(sum[i] / weights);
    return true;
}

long long Replay::find(const std::string& position) const {
    std::string name = position;
    long long offset = 0;
    const size_t sign = name.find_last_of("+-");
    if (sign != std::string::npos && sign > 0 && sign + 1 < name.size() &&
        name.find_first_not_of("0123456789", sign + 1) == std::string::npos) {
        offset = std::atoll(name.c_str() + sign + 1) * (name[sign] == '-' ? -1 : 1);
        name.resize(sign);
    }
    long long frame = -1;
    if (name.rfind("frame:", 0) == 0) name.erase(0, 6);
    if (!name.empty() && name.find_first_not_of("0123456789") == std::string::npos) {
        frame = std::atoll(name.c_str());
    } else {
        int nth = 1;
        const size_t hash = name.find('#');
        if (hash != std::string::npos) {
            nth = std::max(1, std::atoi(name.c_str() + hash + 1));
            name.resize(hash);
        }
        const bool prefix = !name.empty() && name.back() == ':';
        for (const Tag& t : tags_) {
            if (prefix ? t.name.rfind(name, 0) != 0 : t.name != name) continue;
            if (--nth == 0) {
                frame = t.frame;
                break;
            }
        }
        if (frame < 0) return -1;
    }
    return std::clamp<long long>(frame + offset, 0, long long(frames_.size()) - 1);
}

size_t Replay::indexOf(uint32_t recorded) const {
    auto it = std::lower_bound(frames_.begin(), frames_.end(), recorded, [](const Entry& e, uint32_t f) { return e.frame.index < f; });
    return std::min<size_t>(size_t(it - frames_.begin()), frames_.size() - 1);
}

size_t Replay::sessionStart(size_t index) const {
    while (index > 0 && (frames_[index].frame.flags & SWE1R_CAPTURE_PHOTO) && (frames_[index - 1].frame.flags & SWE1R_CAPTURE_PHOTO))
        --index;
    return index;
}

bool Replay::apply(size_t index) {
    const Entry& e = frames_[index];
    packed_.resize(e.frame.packedSize);
    _fseeki64(file_, e.packed, SEEK_SET);
    if (std::fread(packed_.data(), 1, packed_.size(), file_) != packed_.size()) return false;
    delta_.resize(header_.bridgeSize);
    if (e.frame.packedSize == header_.bridgeSize) {
        std::memcpy(delta_.data(), packed_.data(), delta_.size()); // (stored as it was)
    } else {
        SIZE_T got = 0;
        if (!Decompress(static_cast<DECOMPRESSOR_HANDLE>(decompressor_), packed_.data(), packed_.size(), delta_.data(), delta_.size(), &got) ||
            got != delta_.size())
            return false;
    }
    uint8_t* state = reinterpret_cast<uint8_t*>(bridge_.get());
    if (e.frame.flags & SWE1R_CAPTURE_KEYFRAME) std::memcpy(state, delta_.data(), delta_.size());
    else
        for (size_t i = 0; i < delta_.size(); ++i) state[i] ^= delta_[i];
    // Its input; its key events onto the block's ring.
    Swe1rPicture& b = *block_;
    const Swe1rCaptureInput& in = e.frame.input;
    b.photo = (e.frame.flags & SWE1R_CAPTURE_PHOTO) ? 1u : 0u;
    b.menuOpen = 0;
    b.cursor[0] = in.cursor[0];
    b.cursor[1] = in.cursor[1];
    b.buttons = in.buttons;
    b.wheel = in.wheel;
    b.mouseDelta[0] = in.mouseDelta[0];
    b.mouseDelta[1] = in.mouseDelta[1];
    b.width = e.frame.width;
    b.height = e.frame.height;
    if (e.frame.keyEvents) {
        std::vector<uint32_t> keys(e.frame.keyEvents);
        _fseeki64(file_, e.keys, SEEK_SET);
        if (std::fread(keys.data(), 4, keys.size(), file_) == keys.size())
            for (uint32_t k : keys) b.keys[b.keyCount++ % SWE1R_PICTURE_KEYS] = k;
    }
    return true;
}

bool Replay::go(size_t index) {
    if (index >= frames_.size()) return false;
    if (index == index_) return true;
    size_t from = index_ == SIZE_MAX || index < index_ ? index : index_ + 1;
    // Far ahead or behind: from the key frame before it.
    if (index_ == SIZE_MAX || index < index_ || index - index_ > SWE1R_CAPTURE_KEY_INTERVAL) {
        from = index;
        while (from > 0 && !(frames_[from].frame.flags & SWE1R_CAPTURE_KEYFRAME)) --from;
    }
    for (size_t i = from; i <= index; ++i) {
        if (!apply(i)) {
            index_ = SIZE_MAX;
            return false;
        }
    }
    index_ = index;
    applyFog(frames_[index].frame.index);
    return true;
}

void Replay::applyFog(uint32_t recorded) {
    // The last drawing recorded by then whose fog is known (looked for backwards a little way).
    auto it = std::upper_bound(gfx_.begin(), gfx_.end(), recorded, [](uint32_t f, const Gfx& g) { return f < g.frame; });
    for (int tries = 0; it != gfx_.begin() && tries < 8; ++tries) {
        Gfx& g = *--it;
        if (g.state == 0) {
            // Its commands (swe1r_capture.h): the render states as they go, the fog of the last draw with table fog.
            g.state = -1;
            std::vector<uint8_t> packed(g.packedSize), raw(g.rawSize);
            _fseeki64(file_, g.data, SEEK_SET);
            if (std::fread(packed.data(), 1, packed.size(), file_) != packed.size()) continue;
            if (g.packedSize == g.rawSize) {
                raw = packed;
            } else {
                SIZE_T got = 0;
                if (!Decompress(static_cast<DECOMPRESSOR_HANDLE>(decompressor_), packed.data(), packed.size(), raw.data(), raw.size(), &got) ||
                    got != raw.size())
                    continue;
            }
            uint32_t rs[256] = {};
            size_t p = 0;
            auto word = [&](size_t at) { uint32_t v = 0; if (at + 4 <= raw.size()) std::memcpy(&v, raw.data() + at, 4); return v; };
            bool known = true;
            while (known && p + 4 <= raw.size()) {
                const uint32_t op = word(p);
                p += 4;
                switch (op) {
                case SWE1R_OP_SNAPSHOT:
                    for (int i = 0; i < 256; ++i) rs[i] = word(p + size_t(i) * 4);
                    p += 4 * 288;
                    break;
                case SWE1R_OP_STATE:
                    if (word(p) < 256) rs[word(p)] = word(p + 4);
                    p += 8;
                    break;
                case SWE1R_OP_STAGE: p += 12; break;
                case SWE1R_OP_TEXTURE: p += 12; break;
                case SWE1R_OP_VIEWPORT: p += 44; break;
                case SWE1R_OP_DRAW: {
                    const uint32_t fvf = word(p + 4), vertices = word(p + 8), indices = word(p + 12);
                    p += 16;
                    const uint32_t texCount = (fvf >> 8) & 15;
                    const uint32_t stride = 12 + ((fvf & 0xE) == 4 ? 4 : 0) + ((fvf & 0x40) ? 4 : 0) + ((fvf & 0x80) ? 4 : 0) + 8 * texCount;
                    p += (size_t(stride) * vertices + 2 * size_t(indices) + 3) & ~size_t(3);
                    // (28 FOGENABLE, 34 FOGCOLOR, 35 FOGTABLEMODE, 36 FOGTABLESTART, 37 FOGTABLEEND)
                    if (rs[28] && rs[35]) {
                        g.state = 1;
                        g.fogColor = rs[34] | 0xff000000u;
                        std::memcpy(&g.fogStart, &rs[36], 4);
                        std::memcpy(&g.fogEnd, &rs[37], 4);
                    }
                    break;
                }
                case SWE1R_OP_CLEAR: p += 16 + 16 * size_t(word(p)); break;
                case SWE1R_OP_FILL: p += 32; break;
                case SWE1R_OP_WRITE: p += 28; break;
                case SWE1R_OP_BLIT: p += 40; break;
                case SWE1R_OP_FOR: p += 4; break;
                default: known = false; break;
                }
            }
        }
        if (g.state == 1) {
            block_->fogColor = g.fogColor;
            block_->fogStart = g.fogStart;
            block_->fogEnd = g.fogEnd;
            return;
        }
    }
}

} // namespace swe1r
