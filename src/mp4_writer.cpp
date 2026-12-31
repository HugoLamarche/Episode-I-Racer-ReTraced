#include "mp4_writer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

constexpr uint32_t VideoTimescale = 90000;
constexpr uint32_t MovieTimescale = 1000;

// A box tree written into bytes: begin() / end() around each box (its size filled in at end).
struct Bytes {
    std::vector<uint8_t> b;
    std::vector<size_t> open;
    void u8(uint32_t v) { b.push_back(uint8_t(v)); }
    void u16(uint32_t v) { u8(v >> 8), u8(v); }
    void u24(uint32_t v) { u8(v >> 16), u8(v >> 8), u8(v); }
    void u32(uint32_t v) { u16(v >> 16), u16(v); }
    void u64(uint64_t v) { u32(uint32_t(v >> 32)), u32(uint32_t(v)); }
    void four(const char* c) { b.insert(b.end(), c, c + 4); }
    void zeros(size_t n) { b.insert(b.end(), n, 0); }
    void data(const std::vector<uint8_t>& d) { b.insert(b.end(), d.begin(), d.end()); }
    void data(const uint8_t* d, size_t n) { b.insert(b.end(), d, d + n); }
    void begin(const char* type) {
        open.push_back(b.size());
        u32(0);
        four(type);
    }
    void full(const char* type, uint32_t version, uint32_t flags) {
        begin(type);
        u8(version);
        u24(flags);
    }
    void end() {
        const size_t at = open.back();
        open.pop_back();
        const uint32_t size = uint32_t(b.size() - at);
        b[at] = uint8_t(size >> 24), b[at + 1] = uint8_t(size >> 16), b[at + 2] = uint8_t(size >> 8), b[at + 3] = uint8_t(size);
    }
    void matrix() {
        const uint32_t m[9] = {0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000};
        for (uint32_t v : m) u32(v);
    }
};

// The NAL units of an Annex B stream (without their start codes).
std::vector<std::pair<const uint8_t*, size_t>> nalUnits(const uint8_t* p, size_t n) {
    std::vector<std::pair<const uint8_t*, size_t>> units;
    size_t i = 0, start = SIZE_MAX;
    while (i + 2 < n) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
            if (start != SIZE_MAX) {
                size_t e = i;
                while (e > start && p[e - 1] == 0) --e; // (a 4-byte start code's leading zero)
                units.push_back({p + start, e - start});
            }
            i += 3;
            start = i;
        } else {
            ++i;
        }
    }
    if (start != SIZE_MAX && start < n) units.push_back({p + start, n - start});
    return units;
}

// A NAL unit's payload with its emulation prevention bytes taken out.
std::vector<uint8_t> unescaped(const uint8_t* p, size_t n) {
    std::vector<uint8_t> out;
    out.reserve(n);
    int zeros = 0;
    for (size_t i = 0; i < n; ++i) {
        if (zeros >= 2 && p[i] == 3) {
            zeros = 0;
            continue;
        }
        zeros = p[i] == 0 ? zeros + 1 : 0;
        out.push_back(p[i]);
    }
    return out;
}

// AV1 OBUs: type, start, total size (header and payload).
struct Obu {
    int type;
    const uint8_t* start;
    size_t size;
};
std::vector<Obu> obus(const uint8_t* p, size_t n) {
    std::vector<Obu> out;
    size_t i = 0;
    while (i < n) {
        const uint8_t header = p[i];
        const int type = (header >> 3) & 0xF;
        const bool extension = (header >> 2) & 1, hasSize = (header >> 1) & 1;
        size_t at = i + 1 + (extension ? 1 : 0);
        uint64_t payload = 0;
        if (hasSize) {
            for (int k = 0; k < 8 && at < n; ++k) {
                const uint8_t byte = p[at++];
                payload |= uint64_t(byte & 0x7F) << (7 * k);
                if (!(byte & 0x80)) break;
            }
        } else {
            payload = n - at;
        }
        const size_t total = size_t(at - i + payload);
        if (i + total > n) break;
        out.push_back({type, p + i, total});
        i += total;
    }
    return out;
}

struct BitReader {
    const uint8_t* p;
    size_t n, bit = 0;
    uint32_t read(int count) {
        uint32_t v = 0;
        for (int k = 0; k < count; ++k, ++bit) v = (v << 1) | (bit / 8 < n ? (p[bit / 8] >> (7 - bit % 8)) & 1 : 0);
        return v;
    }
};

} // namespace

bool Mp4Writer::open(const std::filesystem::path& path, const Video& video, const Audio* audio) {
    close();
    video_ = video;
    hasAudio_ = audio != nullptr;
    if (audio) audio_ = *audio;
    videoTrack_ = audioTrack_ = {};
    pendingVideo_.clear();
    pendingAudio_.clear();
    pendingBytes_ = 0;
    firstUs_ = -1;
    lastUs_ = 0;
    videoTicks_ = 0;
    moofs_.clear();
    sequence_ = 0;
    if (video.codec == Codec::AV1) {
        for (const Obu& o : obus(video.headers.data(), video.headers.size()))
            if (o.type == 1) sequenceHeader_.assign(o.start, o.start + o.size);
    }
    if (_wfopen_s(&file_, path.c_str(), L"wb") != 0) file_ = nullptr;
    if (!file_) return false;
    writeFailed_ = false;
    written_ = 0;
    Bytes head;
    head.begin("ftyp");
    head.four("isom");
    head.u32(0x200);
    head.four("isom");
    head.four("iso2");
    head.four("iso6");
    head.four("mp41");
    if (video.codec == Codec::AV1) head.four("av01");
    head.end();
    put(head.b.data(), head.b.size());
    // The tracks, for the fragments (made free space at the end).
    initialMoovAt_ = written_;
    const std::vector<uint8_t> moov = movie(true);
    put(moov.data(), moov.size());
    fflush(file_);
    return true;
}

void Mp4Writer::put(const void* data, size_t size) {
    if (!file_ || !size) return;
    if (fwrite(data, 1, size, file_) != size) writeFailed_ = true;
    written_ += size;
}

double Mp4Writer::seconds() const { return firstUs_ < 0 ? 0.0 : double(lastUs_ - firstUs_) / 1e6; }

void Mp4Writer::writeVideo(const std::vector<uint8_t>& frame, int64_t timeUs, bool key) {
    if (!file_) return;
    std::vector<uint8_t> sample;
    sample.reserve(frame.size() + sequenceHeader_.size() + 64);
    if (video_.codec == Codec::AV1) {
        // Its OBUs without temporal delimiters; a key frame starts with the sequence header.
        bool hasHeader = false;
        const auto list = obus(frame.data(), frame.size());
        for (const Obu& o : list) hasHeader |= o.type == 1;
        if (key && !hasHeader) sample.insert(sample.end(), sequenceHeader_.begin(), sequenceHeader_.end());
        for (const Obu& o : list)
            if (o.type != 2) sample.insert(sample.end(), o.start, o.start + o.size);
    } else {
        // Length-prefixed NAL units, without parameter sets (they are in the sample entry) or delimiters.
        for (const auto& [p, n] : nalUnits(frame.data(), frame.size())) {
            if (!n) continue;
            const int type = video_.codec == Codec::H264 ? (p[0] & 0x1F) : ((p[0] >> 1) & 0x3F);
            const bool skip = video_.codec == Codec::H264 ? (type == 7 || type == 8 || type == 9) : (type >= 32 && type <= 35);
            if (skip) continue;
            const uint32_t size = uint32_t(n);
            const uint8_t length[4] = {uint8_t(size >> 24), uint8_t(size >> 16), uint8_t(size >> 8), uint8_t(size)};
            sample.insert(sample.end(), length, length + 4);
            sample.insert(sample.end(), p, p + n);
        }
    }
    if (sample.empty()) return;
    if (firstUs_ < 0) firstUs_ = timeUs;
    lastUs_ = timeUs;
    pendingBytes_ += sample.size();
    pendingVideo_.push_back({std::move(sample), timeUs, key});
    // (a fragment a second)
    if (pendingVideo_.size() >= 2 && timeUs - pendingVideo_.front().timeUs >= 1000000) flush(false);
}

void Mp4Writer::writeAudio(const uint8_t* data, size_t size) {
    if (!file_ || !hasAudio_ || !size) return;
    pendingBytes_ += size;
    pendingAudio_.emplace_back(data, data + size);
}

void Mp4Writer::flush(bool last) {
    const size_t videoCount = last ? pendingVideo_.size() : pendingVideo_.size() - std::min<size_t>(pendingVideo_.size(), 1);
    const size_t audioCount = pendingAudio_.size();
    if (!file_ || (!videoCount && !audioCount)) return;
    // Durations (90 kHz) from the times, rounded as times from the first frame (no drift); the very
    // last frame a frame long.
    auto tick = [&](int64_t us) { return int64_t(std::llround(double(us - firstUs_) * VideoTimescale / 1e6)); };
    std::vector<uint32_t> durations(videoCount);
    uint64_t videoBytes = 0, audioBytes = 0;
    for (size_t i = 0; i < videoCount; ++i) {
        durations[i] = i + 1 < pendingVideo_.size()
                           ? uint32_t(std::max<int64_t>(tick(pendingVideo_[i + 1].timeUs) - tick(pendingVideo_[i].timeUs), 1))
                           : VideoTimescale / std::max(video_.fps, 1u);
        videoBytes += pendingVideo_[i].bytes.size();
    }
    for (const auto& a : pendingAudio_) audioBytes += a.size();

    Bytes f;
    f.begin("moof");
    f.full("mfhd", 0, 0);
    f.u32(++sequence_);
    f.end();
    std::vector<size_t> dataOffsets; // (each trun's, filled in once the moof's size is known)
    auto traf = [&](uint32_t id, uint64_t decodeTime, size_t count, auto sizeOf, auto durationOf, auto flagsOf) {
        f.begin("traf");
        f.full("tfhd", 0, 0x020000); // (offsets from the moof)
        f.u32(id);
        f.end();
        f.full("tfdt", 1, 0);
        f.u64(decodeTime);
        f.end();
        f.full("trun", 0, 0x000701); // data offset; each sample's duration, size, flags
        f.u32(uint32_t(count));
        dataOffsets.push_back(f.b.size());
        f.u32(0);
        for (size_t i = 0; i < count; ++i) f.u32(durationOf(i)), f.u32(sizeOf(i)), f.u32(flagsOf(i));
        f.end();
        f.end();
    };
    if (videoCount)
        traf(1, videoTicks_, videoCount, [&](size_t i) { return uint32_t(pendingVideo_[i].bytes.size()); },
             [&](size_t i) { return durations[i]; },
             [&](size_t i) { return pendingVideo_[i].key ? 0x02000000u : 0x01010000u; }); // (key: depends on nothing; else not a sync sample)
    if (audioCount)
        traf(2, uint64_t(audioTrack_.sizes.size()) * 1024, audioCount, [&](size_t i) { return uint32_t(pendingAudio_[i].size()); },
             [](size_t) { return 1024u; }, [](size_t) { return 0x02000000u; });
    f.end(); // moof
    const uint64_t moofAt = written_;
    const uint64_t dataAt = moofAt + f.b.size() + 8; // (after the mdat's header)
    size_t run = 0;
    auto setOffset = [&](uint64_t value) {
        const size_t at = dataOffsets[run++];
        for (int i = 0; i < 4; ++i) f.b[at + i] = uint8_t(value >> (24 - 8 * i));
    };
    if (videoCount) setOffset(dataAt - moofAt);
    if (audioCount) setOffset(dataAt - moofAt + videoBytes);
    moofs_.push_back(moofAt);
    put(f.b.data(), f.b.size());
    const uint64_t mdatSize = 8 + videoBytes + audioBytes; // (a second of video: well under 4 GB)
    const uint8_t header[8] = {uint8_t(mdatSize >> 24), uint8_t(mdatSize >> 16), uint8_t(mdatSize >> 8), uint8_t(mdatSize), 'm', 'd', 'a', 't'};
    put(header, 8);
    // The samples, where they are kept for the index at the end.
    for (size_t i = 0; i < videoCount; ++i) {
        const Pending& sample = pendingVideo_[i];
        videoTrack_.offsets.push_back(written_);
        videoTrack_.sizes.push_back(uint32_t(sample.bytes.size()));
        videoTrack_.durations.push_back(durations[i]);
        if (sample.key) videoTrack_.keyFrames.push_back(uint32_t(videoTrack_.sizes.size()));
        videoTicks_ += durations[i];
        put(sample.bytes.data(), sample.bytes.size());
        pendingBytes_ -= sample.bytes.size();
    }
    for (const auto& a : pendingAudio_) {
        audioTrack_.offsets.push_back(written_);
        audioTrack_.sizes.push_back(uint32_t(a.size()));
        put(a.data(), a.size());
        pendingBytes_ -= a.size();
    }
    pendingVideo_.erase(pendingVideo_.begin(), pendingVideo_.begin() + ptrdiff_t(videoCount));
    pendingAudio_.clear();
    if (fflush(file_) != 0) writeFailed_ = true; // (on the disk as it goes: what a crash keeps)
}

bool Mp4Writer::close() {
    if (!file_) return false;
    flush(true);
    // The whole index at the end; then the first moov and the fragments' moofs made free space (an
    // ordinary MP4: every program plays it).
    const std::vector<uint8_t> moov = movie(false);
    put(moov.data(), moov.size());
    auto makeFree = [&](uint64_t at) {
        if (_fseeki64(file_, int64_t(at + 4), SEEK_SET) != 0 || fwrite("free", 1, 4, file_) != 4) writeFailed_ = true;
    };
    makeFree(initialMoovAt_);
    for (uint64_t at : moofs_) makeFree(at);
    const bool ok = fclose(file_) == 0 && !writeFailed_;
    file_ = nullptr;
    sequenceHeader_.clear();
    pendingVideo_.clear();
    pendingAudio_.clear();
    pendingBytes_ = 0;
    moofs_.clear();
    return ok;
}

std::vector<uint8_t> Mp4Writer::movie(bool initial) const {
    const std::vector<uint32_t>& durations = videoTrack_.durations;
    const uint64_t videoTicks = videoTicks_;
    // (the initial moov has the sound's track if there is to be sound; the last one if it came)
    const bool withAudio = hasAudio_ && (initial || !audioTrack_.sizes.empty());
    const uint64_t audioSamples = uint64_t(audioTrack_.sizes.size()) * 1024;
    const uint64_t videoMs = videoTicks * MovieTimescale / VideoTimescale;
    const uint64_t audioMs = hasAudio_ ? audioSamples * MovieTimescale / std::max(audio_.sampleRate, 1u) : 0;

    Bytes m;
    m.begin("moov");
    m.full("mvhd", 0, 0);
    m.u32(0), m.u32(0); // creation, modification
    m.u32(MovieTimescale);
    m.u32(uint32_t(std::max(videoMs, audioMs)));
    m.u32(0x00010000); // rate
    m.u16(0x0100);     // volume
    m.zeros(10);
    m.matrix();
    m.zeros(24);
    m.u32(withAudio ? 3 : 2); // next track id
    m.end(); // mvhd

    auto sampleTable = [&](const Track& track, const std::vector<uint32_t>& sampleDurations, bool video) {
        m.begin("stbl");
        m.full("stsd", 0, 0);
        m.u32(1);
        if (video) {
            const char* type = video_.codec == Codec::H264 ? "avc1" : video_.codec == Codec::H265 ? "hvc1" : "av01";
            m.begin(type);
            m.zeros(6);
            m.u16(1); // data reference
            m.zeros(16);
            m.u16(video_.width);
            m.u16(video_.height);
            m.u32(0x00480000), m.u32(0x00480000); // 72 dpi
            m.u32(0);
            m.u16(1); // frames per sample
            m.zeros(32); // compressor name
            m.u16(0x0018);
            m.u16(0xFFFF);
            const auto units = nalUnits(video_.headers.data(), video_.headers.size());
            if (video_.codec == Codec::H264) {
                std::pair<const uint8_t*, size_t> sps{nullptr, 0}, pps{nullptr, 0};
                for (const auto& u : units) {
                    if (u.second && (u.first[0] & 0x1F) == 7) sps = u;
                    if (u.second && (u.first[0] & 0x1F) == 8) pps = u;
                }
                m.begin("avcC");
                m.u8(1);
                m.u8(sps.second > 3 ? sps.first[1] : 100);
                m.u8(sps.second > 3 ? sps.first[2] : 0);
                m.u8(sps.second > 3 ? sps.first[3] : 51);
                m.u8(0xFF); // 4-byte lengths
                m.u8(0xE1);
                m.u16(uint32_t(sps.second));
                m.data(sps.first, sps.second);
                m.u8(1);
                m.u16(uint32_t(pps.second));
                m.data(pps.first, pps.second);
                const uint8_t profile = sps.second > 3 ? sps.first[1] : 100;
                if (profile == 100 || profile == 110 || profile == 122 || profile == 244) {
                    m.u8(0xFC | (video_.chroma444 ? 3 : 1));
                    m.u8(0xF8 | (video_.bitDepth - 8));
                    m.u8(0xF8 | (video_.bitDepth - 8));
                    m.u8(0);
                }
                m.end();
            } else if (video_.codec == Codec::H265) {
                std::pair<const uint8_t*, size_t> sets[3] = {}; // VPS, SPS, PPS
                for (const auto& u : units) {
                    if (!u.second) continue;
                    const int t = (u.first[0] >> 1) & 0x3F;
                    if (t >= 32 && t <= 34) sets[t - 32] = u;
                }
                // The profile, tier and level as the encoder wrote them (the SPS's first bytes).
                const std::vector<uint8_t> sps = unescaped(sets[1].first, sets[1].second);
                m.begin("hvcC");
                m.u8(1);
                if (sps.size() >= 15) {
                    m.data(sps.data() + 3, 12);
                } else {
                    m.u8(video_.chroma444 ? 4 : video_.bitDepth > 8 ? 2 : 1);
                    m.u32(0);
                    m.zeros(6);
                    m.u8(153);
                }
                m.u16(0xF000);
                m.u8(0xFC);
                m.u8(0xFC | (video_.chroma444 ? 3 : 1));
                m.u8(0xF8 | (video_.bitDepth - 8));
                m.u8(0xF8 | (video_.bitDepth - 8));
                m.u16(0);    // average frame rate
                m.u8(0x0F);  // one temporal layer, nested, 4-byte lengths
                m.u8(3);
                for (int i = 0; i < 3; ++i) {
                    m.u8(0x80 | (32 + i));
                    m.u16(1);
                    m.u16(uint32_t(sets[i].second));
                    m.data(sets[i].first, sets[i].second);
                }
                m.end();
            } else {
                // av1C: from the sequence header (its profile, level, tier).
                uint32_t profile = 0, level = 13, tier = 0;
                if (!sequenceHeader_.empty()) {
                    const uint8_t header = sequenceHeader_[0];
                    size_t at = 1 + ((header >> 2) & 1);
                    if ((header >> 1) & 1)
                        while (at < sequenceHeader_.size() && (sequenceHeader_[at++] & 0x80)) {}
                    BitReader r{sequenceHeader_.data() + at, sequenceHeader_.size() - at};
                    profile = r.read(3);
                    r.read(1); // still picture
                    if (r.read(1)) {
                        level = r.read(5);
                    } else if (!r.read(1)) { // no timing info (as written)
                        r.read(1);           // initial display delay
                        r.read(5);           // operating points - 1
                        r.read(12);          // operating point idc
                        level = r.read(5);
                        if (level > 7) tier = r.read(1);
                    }
                }
                m.begin("av1C");
                m.u8(0x81);
                m.u8((profile << 5) | (level & 0x1F));
                m.u8((tier << 7) | ((video_.bitDepth > 8 ? 1 : 0) << 6) | (1 << 3) | (1 << 2));
                m.u8(0);
                m.data(sequenceHeader_);
                m.end();
            }
            m.begin("colr");
            m.four("nclx");
            m.u16(video_.hdr ? 9 : 1);
            m.u16(video_.hdr ? 16 : 1);
            m.u16(video_.hdr ? 9 : 1);
            m.u8(0); // limited range
            m.end();
            if (video_.hdr) {
                // The mastering display (BT.2020, D65; G, B, R) and the content's light levels.
                m.begin("mdcv");
                const uint16_t primaries[8] = {8500, 39850, 6550, 2300, 35400, 14600, 15635, 16450};
                for (uint16_t v : primaries) m.u16(v);
                m.u32(uint32_t(video_.peakNits * 10000.0f));
                m.u32(1);
                m.end();
                m.begin("clli");
                m.u16(uint32_t(std::clamp(video_.peakNits, 1.0f, 65535.0f)));
                m.u16(uint32_t(std::clamp(video_.averageNits, 1.0f, 65535.0f)));
                m.end();
            }
            m.end(); // sample entry
        } else {
            m.begin("mp4a");
            m.zeros(6);
            m.u16(1);
            m.zeros(8);
            m.u16(audio_.channels);
            m.u16(16);
            m.u16(0), m.u16(0);
            m.u32(audio_.sampleRate << 16);
            m.full("esds", 0, 0);
            auto descriptor = [&](uint8_t tag, size_t length) {
                m.u8(tag);
                m.u8(0x80), m.u8(0x80), m.u8(0x80);
                m.u8(uint8_t(length));
            };
            const size_t asc = audio_.config.size();
            descriptor(3, 3 + 5 + 13 + 5 + asc + 5 + 1);
            m.u16(2); // ES id
            m.u8(0);
            descriptor(4, 13 + 5 + asc);
            m.u8(0x40); // AAC
            m.u8(0x15); // audio stream
            m.u24(0);
            m.u32(audio_.bitrate);
            m.u32(audio_.bitrate);
            descriptor(5, asc);
            m.data(audio_.config);
            descriptor(6, 1);
            m.u8(2);
            m.end(); // esds
            m.end(); // mp4a
        }
        m.end(); // stsd
        // Durations, run-length.
        m.full("stts", 0, 0);
        std::vector<std::pair<uint32_t, uint32_t>> runs;
        for (uint32_t d : sampleDurations) {
            if (!runs.empty() && runs.back().second == d) ++runs.back().first;
            else runs.push_back({1, d});
        }
        m.u32(uint32_t(runs.size()));
        for (const auto& [count, d] : runs) m.u32(count), m.u32(d);
        m.end();
        if (video && track.keyFrames.size() < track.sizes.size()) {
            m.full("stss", 0, 0);
            m.u32(uint32_t(track.keyFrames.size()));
            for (uint32_t k : track.keyFrames) m.u32(k);
            m.end();
        }
        m.full("stsc", 0, 0);
        m.u32(track.sizes.empty() ? 0 : 1);
        if (!track.sizes.empty()) m.u32(1), m.u32(1), m.u32(1); // each sample its own chunk
        m.end();
        m.full("stsz", 0, 0);
        m.u32(0);
        m.u32(uint32_t(track.sizes.size()));
        for (uint32_t s : track.sizes) m.u32(s);
        m.end();
        m.full("co64", 0, 0);
        m.u32(uint32_t(track.offsets.size()));
        for (uint64_t o : track.offsets) m.u64(o);
        m.end();
        m.end(); // stbl
    };
    auto trak = [&](uint32_t id, bool video, uint64_t movieDuration, uint32_t timescale, uint64_t mediaDuration, const Track& track,
                    const std::vector<uint32_t>& sampleDurations) {
        m.begin("trak");
        m.full("tkhd", 0, 3);
        m.u32(0), m.u32(0);
        m.u32(id);
        m.u32(0);
        m.u32(uint32_t(movieDuration));
        m.zeros(8);
        m.u16(0), m.u16(0); // layer, group
        m.u16(video ? 0 : 0x0100);
        m.u16(0);
        m.matrix();
        m.u32(video ? video_.width << 16 : 0);
        m.u32(video ? video_.height << 16 : 0);
        m.end();
        m.begin("mdia");
        m.full("mdhd", 0, 0);
        m.u32(0), m.u32(0);
        m.u32(timescale);
        m.u32(uint32_t(mediaDuration));
        m.u16(0x55C4); // "und"
        m.u16(0);
        m.end();
        m.full("hdlr", 0, 0);
        m.u32(0);
        m.four(video ? "vide" : "soun");
        m.zeros(12);
        const char* name = video ? "EP1ReTraced video" : "EP1ReTraced audio";
        m.data(reinterpret_cast<const uint8_t*>(name), std::strlen(name) + 1);
        m.end();
        m.begin("minf");
        if (video) {
            m.full("vmhd", 0, 1);
            m.zeros(8);
        } else {
            m.full("smhd", 0, 0);
            m.zeros(4);
        }
        m.end();
        m.begin("dinf");
        m.full("dref", 0, 0);
        m.u32(1);
        m.full("url ", 0, 1);
        m.end();
        m.end();
        m.end();
        sampleTable(track, sampleDurations, video);
        m.end(); // minf
        m.end(); // mdia
        m.end(); // trak
    };
    trak(1, true, videoMs, VideoTimescale, videoTicks, videoTrack_, durations);
    if (withAudio) {
        std::vector<uint32_t> audioDurations(audioTrack_.sizes.size(), 1024);
        trak(2, false, audioMs, audio_.sampleRate, audioSamples, audioTrack_, audioDurations);
    }
    if (initial) {
        // The fragments' defaults (each fragment gives its samples' own).
        m.begin("mvex");
        for (uint32_t id = 1; id <= (withAudio ? 2u : 1u); ++id) {
            m.full("trex", 0, 0);
            m.u32(id);
            m.u32(1); // sample description
            m.u32(0), m.u32(0), m.u32(0);
            m.end();
        }
        m.end();
    }
    m.end(); // moov
    return m.b;
}
