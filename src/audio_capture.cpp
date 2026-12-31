#include "audio_capture.h"

#include <windows.h>

#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mmdeviceapi.h>
#include <wmcodecdsp.h>

#include <algorithm>
#include <cstring>
#include <memory>

#pragma comment(lib, "mmdevapi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "wmcodecdspuuid.lib")
#pragma comment(lib, "ole32.lib")

namespace {

template <typename T> void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

// ActivateAudioInterfaceAsync's answer, waited for.
class Activation : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ~Activation() { CloseHandle(done); }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = InterlockedDecrement(&refs_);
        if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (id == __uuidof(IUnknown) || id == __uuidof(IActivateAudioInterfaceCompletionHandler)) {
            *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        } else if (id == __uuidof(IAgileObject)) {
            *out = static_cast<IAgileObject*>(this);
        } else {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        SetEvent(done);
        return S_OK;
    }

private:
    LONG refs_ = 1;
};

// Windows' AAC encoder: 16-bit PCM in, raw AAC frames out.
class AacEncoder {
public:
    bool init(uint32_t bitrate) {
        if (FAILED(CoCreateInstance(CLSID_AACMFTEncoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&mft_)))) return false;
        IMFMediaType* out = nullptr;
        IMFMediaType* in = nullptr;
        bool ok = SUCCEEDED(MFCreateMediaType(&out)) && SUCCEEDED(MFCreateMediaType(&in));
        if (ok) {
            out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            out->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            out->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            out->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, AudioCapture::SampleRate);
            out->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, AudioCapture::Channels);
            out->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, std::clamp(bitrate, 96000u, 192000u) / 8);
            out->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0); // raw frames
            in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, AudioCapture::SampleRate);
            in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, AudioCapture::Channels);
            in->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 2 * AudioCapture::Channels);
            in->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, AudioCapture::SampleRate * 2 * AudioCapture::Channels);
            ok = SUCCEEDED(mft_->SetOutputType(0, out, 0)) && SUCCEEDED(mft_->SetInputType(0, in, 0));
        }
        release(out);
        release(in);
        if (!ok) return false;
        MFT_OUTPUT_STREAM_INFO info{};
        mft_->GetOutputStreamInfo(0, &info);
        outputSize_ = std::max<DWORD>(info.cbSize, 8192);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }
    ~AacEncoder() { release(mft_); }
    void push(const int16_t* pcm, size_t frames, std::vector<std::vector<uint8_t>>& out) {
        if (!mft_ || !frames) return;
        const DWORD bytes = DWORD(frames * 2 * AudioCapture::Channels);
        IMFMediaBuffer* buffer = nullptr;
        IMFSample* sample = nullptr;
        if (SUCCEEDED(MFCreateMemoryBuffer(bytes, &buffer)) && SUCCEEDED(MFCreateSample(&sample))) {
            BYTE* data = nullptr;
            if (SUCCEEDED(buffer->Lock(&data, nullptr, nullptr))) {
                std::memcpy(data, pcm, bytes);
                buffer->Unlock();
                buffer->SetCurrentLength(bytes);
                sample->AddBuffer(buffer);
                sample->SetSampleTime(LONGLONG(samples_) * 10000000 / AudioCapture::SampleRate);
                sample->SetSampleDuration(LONGLONG(frames) * 10000000 / AudioCapture::SampleRate);
                samples_ += frames;
                if (mft_->ProcessInput(0, sample, 0) == MF_E_NOTACCEPTING) {
                    drain(out);
                    mft_->ProcessInput(0, sample, 0);
                }
            }
        }
        release(sample);
        release(buffer);
        drain(out);
    }
    void finish(std::vector<std::vector<uint8_t>>& out) {
        if (!mft_) return;
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        drain(out);
    }

private:
    void drain(std::vector<std::vector<uint8_t>>& out) {
        for (;;) {
            IMFSample* sample = nullptr;
            IMFMediaBuffer* buffer = nullptr;
            if (FAILED(MFCreateSample(&sample)) || FAILED(MFCreateMemoryBuffer(outputSize_, &buffer))) {
                release(sample);
                release(buffer);
                return;
            }
            sample->AddBuffer(buffer);
            MFT_OUTPUT_DATA_BUFFER output{};
            output.pSample = sample;
            DWORD status = 0;
            const HRESULT hr = mft_->ProcessOutput(0, 1, &output, &status);
            if (SUCCEEDED(hr)) {
                BYTE* data = nullptr;
                DWORD length = 0;
                if (SUCCEEDED(buffer->Lock(&data, nullptr, &length))) {
                    if (length) out.emplace_back(data, data + length);
                    buffer->Unlock();
                }
            }
            if (output.pEvents) output.pEvents->Release();
            release(buffer);
            release(sample);
            if (FAILED(hr)) return; // (MF_E_TRANSFORM_NEED_MORE_INPUT: all out)
        }
    }
    IMFTransform* mft_ = nullptr;
    DWORD outputSize_ = 8192;
    uint64_t samples_ = 0;
};

} // namespace

void AudioCapture::start(uint32_t processId, uint32_t bitrate, int64_t startQpc) {
    stop();
    stopping_ = false;
    state_ = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        frames_.clear();
        error_.clear();
    }
    thread_ = std::thread([this, processId, bitrate, startQpc] { run(processId, bitrate, startQpc); });
}

void AudioCapture::stop() {
    stopping_ = true;
    if (thread_.joinable()) thread_.join();
}

void AudioCapture::take(std::vector<std::vector<uint8_t>>& frames) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& f : frames_) frames.push_back(std::move(f));
    frames_.clear();
}

std::string AudioCapture::lastError() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_;
}

void AudioCapture::run(uint32_t processId, uint32_t bitrate, int64_t startQpc) {
    auto fail = [&](const char* what) {
        std::lock_guard<std::mutex> lock(mutex_);
        error_ = what;
        state_ = -1;
    };
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    IAudioClient* client = nullptr;
    IAudioCaptureClient* capture = nullptr;
    HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {
        // The process's sound, its children's too.
        AUDIOCLIENT_ACTIVATION_PARAMS params{};
        params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        params.ProcessLoopbackParams.TargetProcessId = processId;
        params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
        PROPVARIANT activateParams{};
        activateParams.vt = VT_BLOB;
        activateParams.blob.cbSize = sizeof(params);
        activateParams.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
        Activation* activation = new Activation();
        IActivateAudioInterfaceAsyncOperation* operation = nullptr;
        if (SUCCEEDED(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &activateParams,
                                                  activation, &operation)) &&
            WaitForSingleObject(activation->done, 3000) == WAIT_OBJECT_0) {
            HRESULT result = E_FAIL;
            IUnknown* unknown = nullptr;
            if (SUCCEEDED(operation->GetActivateResult(&result, &unknown)) && SUCCEEDED(result) && unknown)
                unknown->QueryInterface(IID_PPV_ARGS(&client));
            release(unknown);
        }
        release(operation);
        activation->Release();
    }
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = WORD(Channels);
    format.nSamplesPerSec = SampleRate;
    format.wBitsPerSample = 16;
    format.nBlockAlign = WORD(2 * Channels);
    format.nAvgBytesPerSec = SampleRate * format.nBlockAlign;
    auto aacHolder = std::make_unique<AacEncoder>(); // (released before Media Foundation shuts down)
    AacEncoder& aac = *aacHolder;
    if (!client) {
        fail("the game's sound could not be captured (process loopback)");
    } else if (FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 2000000, 0,
                                         &format, nullptr)) ||
               FAILED(client->SetEventHandle(ready)) || FAILED(client->GetService(IID_PPV_ARGS(&capture))) || FAILED(client->Start())) {
        fail("the game's sound capture did not start");
    } else if (!aac.init(bitrate)) {
        fail("no AAC encoder (Media Foundation)");
    } else {
        state_ = 1;
    }

    if (state_ == 1) {
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        // 100 ns units, as the capture's timestamps are.
        const int64_t startHns = int64_t(double(startQpc) * 1e7 / double(frequency.QuadPart));
        uint64_t written = 0; // samples since the start
        std::vector<int16_t> pcm, silence;
        std::vector<std::vector<uint8_t>> encoded;
        auto put = [&](const int16_t* data, size_t frames) {
            aac.push(data, frames, encoded);
            written += frames;
        };
        auto silenceTo = [&](uint64_t sample) {
            while (written < sample) {
                const size_t frames = size_t(std::min<uint64_t>(sample - written, 4800));
                silence.assign(frames * Channels, 0);
                put(silence.data(), frames);
            }
        };
        auto nowSample = [&]() {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            const int64_t hns = int64_t(double(now.QuadPart) * 1e7 / double(frequency.QuadPart)) - startHns;
            return hns > 0 ? uint64_t(hns) * SampleRate / 10000000 : 0;
        };
        while (!stopping_) {
            WaitForSingleObject(ready, 50);
            UINT32 packet = 0;
            bool got = false;
            while (SUCCEEDED(capture->GetNextPacketSize(&packet)) && packet > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                UINT64 devicePosition = 0, qpcPosition = 0;
                if (FAILED(capture->GetBuffer(&data, &frames, &flags, &devicePosition, &qpcPosition))) break;
                got = true;
                pcm.assign(size_t(frames) * Channels, 0);
                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && data) std::memcpy(pcm.data(), data, pcm.size() * sizeof(int16_t));
                capture->ReleaseBuffer(frames);
                // Where it belongs on the recording's clock: a gap filled with silence, what is before
                // the start (or already written) left out.
                size_t skip = 0;
                if (qpcPosition) {
                    const int64_t at = (int64_t(qpcPosition) - startHns) * int64_t(SampleRate) / 10000000;
                    if (at > int64_t(written) + int64_t(SampleRate / 100)) silenceTo(uint64_t(at));
                    const int64_t end = at + int64_t(frames);
                    if (end <= int64_t(written)) continue;
                    if (at < int64_t(written)) skip = size_t(int64_t(written) - at);
                }
                if (skip < frames) put(pcm.data() + skip * Channels, frames - skip);
            }
            // The process silent (no packets): silence up to a moment ago.
            if (!got) {
                const uint64_t now = nowSample(), margin = SampleRate / 5;
                if (now > written + margin + SampleRate / 10) silenceTo(now - margin);
            }
            if (!encoded.empty()) {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto& f : encoded) frames_.push_back(std::move(f));
                encoded.clear();
            }
        }
        silenceTo(nowSample());
        aac.finish(encoded);
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& f : encoded) frames_.push_back(std::move(f));
    }
    if (client) client->Stop();
    release(capture);
    release(client);
    CloseHandle(ready);
    aacHolder.reset();
    MFShutdown();
    CoUninitialize();
}
