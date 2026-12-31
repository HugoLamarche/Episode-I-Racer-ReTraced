#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// One process's sound (and its children's: the game's), as AAC for the recordings: Windows'
// process loopback capture (48 kHz stereo), lined up with the recording's clock from its start
// (silence where the process plays nothing), encoded by Windows' AAC encoder.
class AudioCapture {
public:
    ~AudioCapture() { stop(); }
    // startQpc: the recording's start (QueryPerformanceCounter). bitrate: 96000, 128000, 160000
    // or 192000. Returns at once: the capture starts on its own thread (up to a few seconds), its
    // sound lined up from startQpc all the same; failed() then says if it did not.
    void start(uint32_t processId, uint32_t bitrate, int64_t startQpc);
    bool failed() const { return state_ < 0; }
    // Stops, the last frames encoded (take them after).
    void stop();
    bool running() const { return thread_.joinable(); }
    // The AAC frames (1024 samples each) encoded since the last call.
    void take(std::vector<std::vector<uint8_t>>& frames);
    // Its AudioSpecificConfig (AAC LC, 48 kHz, stereo).
    static std::vector<uint8_t> config() { return {0x11, 0x90}; }
    static constexpr uint32_t SampleRate = 48000, Channels = 2;
    std::string lastError() const;

private:
    void run(uint32_t processId, uint32_t bitrate, int64_t startQpc);

    std::thread thread_;
    std::atomic<bool> stopping_{false};
    std::atomic<int> state_{0}; // 0 starting, 1 running, -1 failed
    mutable std::mutex mutex_;
    std::vector<std::vector<uint8_t>> frames_;
    std::string error_;
};
