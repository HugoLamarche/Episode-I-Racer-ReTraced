#pragma once

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

// An MP4 file written as the frames come: one video track (H.264 avc1, H.265 hvc1 or AV1 av01, its
// colour as nclx, HDR's mastering display and light levels), maybe one AAC track. Frame durations
// from their times (variable rate). Written as a fragmented MP4 (a fragment a second), and made an
// ordinary one when closed (the whole index at the end, the fragments' own boxes made free space):
// a recording cut short by a crash still plays, but for its last second.
class Mp4Writer {
public:
    enum class Codec { H264, H265, AV1 };
    struct Video {
        Codec codec = Codec::H265;
        uint32_t width = 0, height = 0;
        std::vector<uint8_t> headers; // H.264 / H.265: Annex B parameter sets; AV1: its sequence header OBU
        bool hdr = false;             // BT.2020 PQ, else BT.709
        bool chroma444 = false;
        uint32_t bitDepth = 8;
        float peakNits = 1000.0f, averageNits = 400.0f; // HDR: the mastering display's peak, MaxCLL / MaxFALL
        uint32_t fps = 60;            // the last frame's duration
    };
    struct Audio {
        uint32_t sampleRate = 48000, channels = 2;
        uint32_t bitrate = 192000;
        std::vector<uint8_t> config; // AudioSpecificConfig
    };

    ~Mp4Writer() { close(); }
    bool open(const std::filesystem::path& path, const Video& video, const Audio* audio);
    // A video frame (Annex B / OBUs as the encoder wrote them), its time in microseconds.
    void writeVideo(const std::vector<uint8_t>& frame, int64_t timeUs, bool key);
    // An AAC frame (raw, 1024 samples).
    void writeAudio(const uint8_t* data, size_t size);
    bool close();
    bool isOpen() const { return file_ != nullptr; }
    // A write has failed (the disk full, the drive gone): the recording is not whole.
    bool failed() const { return writeFailed_; }
    uint64_t bytes() const { return written_ + pendingBytes_; }
    double seconds() const;

private:
    // The samples written (in fragments), for the index at the end.
    struct Track {
        std::vector<uint64_t> offsets;
        std::vector<uint32_t> sizes;
        std::vector<uint32_t> durations;  // video: 90 kHz
        std::vector<uint32_t> keyFrames;  // video: 1-based sample numbers
    };
    struct Pending {
        std::vector<uint8_t> bytes;
        int64_t timeUs = 0;
        bool key = false;
    };
    void put(const void* data, size_t size);
    // The samples waiting written as one fragment (moof, mdat): the video's but the newest (its
    // duration is known when the next comes), all of them when last.
    void flush(bool last);
    // The moov: initial, the tracks without samples and the fragments' defaults (mvex); else the
    // whole index.
    std::vector<uint8_t> movie(bool initial) const;

    FILE* file_ = nullptr;
    bool writeFailed_ = false; // a write failed (a full disk): close() says so
    Video video_;
    Audio audio_;
    bool hasAudio_ = false;
    Track videoTrack_, audioTrack_;
    std::vector<Pending> pendingVideo_;
    std::vector<std::vector<uint8_t>> pendingAudio_;
    uint64_t pendingBytes_ = 0;
    int64_t firstUs_ = -1, lastUs_ = 0;
    uint64_t videoTicks_ = 0; // the video written, 90 kHz
    uint64_t written_ = 0, initialMoovAt_ = 0;
    std::vector<uint64_t> moofs_; // where each fragment's moof is
    uint32_t sequence_ = 0;
    std::vector<uint8_t> sequenceHeader_; // AV1: put before each key frame
};
