#include "picture.h"

#include <dxgi1_2.h>

namespace {

template <typename T> void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

volatile LONG* word(volatile int32_t& v) { return reinterpret_cast<volatile LONG*>(&v); }

// EP1ReTraced counts as running while it finished a frame within this many milliseconds.
constexpr int32_t ProducerTimeoutMs = 1000;

} // namespace

bool Picture::producerGone() const {
    // Signed: EP1ReTraced may have stamped a tick after this clock was read.
    return int32_t(GetTickCount() - block_->producerAlive) > ProducerTimeoutMs;
}

void Picture::create(ID3D11Device* device, ID3D11DeviceContext* context, UINT width, UINT height, DXGI_FORMAT format) {
    if (!block_) {
        mapping_ = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Swe1rPicture),
                                      name_.c_str());
        if (!mapping_) {
            logf("picture: no shared memory (%lu)\n", GetLastError());
            return;
        }
        block_ = static_cast<Swe1rPicture*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Swe1rPicture)));
        if (!block_) return;
        ZeroMemory(block_, sizeof(*block_));
        block_->magic = SWE1R_PICTURE_MAGIC;
        block_->version = SWE1R_PICTURE_VERSION;
        block_->gameProcess = GetCurrentProcessId();
    }
    // Odd while the textures change: EP1ReTraced lets go of the old ones and waits for the new.
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&block_->generation));
    takeBackHandles(); // (those EP1ReTraced did not import: else left open in it)
    block_->handlesFor = 0; // EP1ReTraced gets the new ones
    block_->colorFormat = uint32_t(format);
    releaseTextures();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    bool ok = true;
    for (int i = 0; i < SWE1R_PICTURE_SLOTS && ok; ++i) {
        ok = SUCCEEDED(device->CreateTexture2D(&td, nullptr, &textures_[i])) &&
             SUCCEEDED(device->CreateShaderResourceView(textures_[i], nullptr, &views_[i]));
        IDXGIResource1* resource = nullptr;
        if (ok) ok = SUCCEEDED(textures_[i]->QueryInterface(__uuidof(IDXGIResource1), (void**)&resource));
        if (ok) ok = SUCCEEDED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                             nullptr, &handles_[i]));
        release(resource);
        // Its depth: R32 float, the same size.
        D3D11_TEXTURE2D_DESC dd = td;
        dd.Format = DXGI_FORMAT_R32_FLOAT;
        if (ok) ok = SUCCEEDED(device->CreateTexture2D(&dd, nullptr, &depthTextures_[i])) &&
                     SUCCEEDED(device->CreateShaderResourceView(depthTextures_[i], nullptr, &depthViews_[i]));
        if (ok) ok = SUCCEEDED(depthTextures_[i]->QueryInterface(__uuidof(IDXGIResource1), (void**)&resource));
        if (ok) ok = SUCCEEDED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                             nullptr, &depthHandles_[i]));
        release(resource);
        // EP1ReTraced's UI over it all: RGBA8, the same size.
        D3D11_TEXTURE2D_DESC od = td;
        od.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (ok) ok = SUCCEEDED(device->CreateTexture2D(&od, nullptr, &overlayTextures_[i])) &&
                     SUCCEEDED(device->CreateShaderResourceView(overlayTextures_[i], nullptr, &overlayViews_[i]));
        if (ok) ok = SUCCEEDED(overlayTextures_[i]->QueryInterface(__uuidof(IDXGIResource1), (void**)&resource));
        if (ok) ok = SUCCEEDED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                             nullptr, &overlayHandles_[i]));
        release(resource);
        if (ok) {
            ID3D11RenderTargetView* rtv = nullptr;
            device->CreateRenderTargetView(overlayTextures_[i], nullptr, &rtv);
            const float none[4] = {0, 0, 0, 0};
            if (rtv) context->ClearRenderTargetView(rtv, none);
            release(rtv);
        }
        D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        if (ok) ok = SUCCEEDED(device->CreateQuery(&qd, &done_[i]));
        if (ok) {
            // Black until EP1ReTraced's first frame.
            ID3D11RenderTargetView* rtv = nullptr;
            device->CreateRenderTargetView(textures_[i], nullptr, &rtv);
            const float black[4] = {0, 0, 0, 1};
            if (rtv) context->ClearRenderTargetView(rtv, black);
            release(rtv);
        }
        block_->textures[i] = 0;
        block_->depthTextures[i] = 0;
        block_->overlayTextures[i] = 0;
        block_->depthParams[i][0] = 0.0f;
        block_->state[i] = SWE1R_SLOT_FREE;
        block_->sequence[i] = 0;
    }
    // Frames as shown, for EP1ReTraced's recordings: the same format and size.
    for (int i = 0; i < SWE1R_CAPTURE_SLOTS; ++i) {
        IDXGIResource1* resource = nullptr;
        const D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
        ok = ok && SUCCEEDED(device->CreateTexture2D(&td, nullptr, &captureTextures_[i])) &&
             SUCCEEDED(device->CreateRenderTargetView(captureTextures_[i], nullptr, &captureTargets_[i])) &&
             SUCCEEDED(captureTextures_[i]->QueryInterface(__uuidof(IDXGIResource1), (void**)&resource)) &&
             SUCCEEDED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
                                                    &captureHandles_[i])) &&
             SUCCEEDED(device->CreateQuery(&qd, &captureDone_[i]));
        release(resource);
        block_->captureTextures[i] = 0;
        block_->captureState[i] = SWE1R_SLOT_FREE;
        block_->captureSequence[i] = 0;
        block_->captureKind[i] = 0;
    }
    if (!ok) {
        logf("picture: could not make the shared textures\n");
        releaseTextures();
    }
    block_->width = width;
    block_->height = height;
    MemoryBarrier();
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&block_->generation));
    logf("picture: %ux%u, generation %lu\n", width, height, block_->generation);
}

void Picture::releaseTextures() {
    for (int i = 0; i < SWE1R_PICTURE_SLOTS; ++i) {
        release(views_[i]);
        release(textures_[i]);
        release(done_[i]);
        if (handles_[i]) CloseHandle(handles_[i]);
        handles_[i] = nullptr;
        release(depthViews_[i]);
        release(depthTextures_[i]);
        release(overlayViews_[i]);
        release(overlayTextures_[i]);
        if (overlayHandles_[i]) CloseHandle(overlayHandles_[i]);
        overlayHandles_[i] = nullptr;
        if (depthHandles_[i]) CloseHandle(depthHandles_[i]);
        depthHandles_[i] = nullptr;
        queried_[i] = retiring_[i] = false;
    }
    for (int i = 0; i < SWE1R_CAPTURE_SLOTS; ++i) {
        release(captureTargets_[i]);
        release(captureTextures_[i]);
        release(captureDone_[i]);
        if (captureHandles_[i]) CloseHandle(captureHandles_[i]);
        captureHandles_[i] = nullptr;
        capturing_[i] = false;
    }
    current_ = -1;
}

double Picture::waitForPictureOf(uint32_t frame, double maxMs) {
    if (!block_ || !views_[0] || !block_->waitForPicture || producerGone()) return 0.0;
    auto madeFrom = [&]() { return current_ >= 0 && block_->slotFrame[current_] && int32_t(block_->slotFrame[current_] - 1 - frame) >= 0; };
    LARGE_INTEGER start, now, frequency;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    double waited = 0.0;
    for (;;) {
        acquire();
        if (madeFrom() || waited >= maxMs) break;
        SwitchToThread(); // (EP1ReTraced is a few ms away: no Sleep, whose 1 ms or more would be too coarse)
        QueryPerformanceCounter(&now);
        waited = double(now.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart);
    }
    return waited;
}

ID3D11ShaderResourceView* Picture::acquire() {
    if (!block_ || !views_[0]) return nullptr;
    if (producerGone()) return nullptr;
    // The newest READY one, if newer than the one shown.
    int newest = -1;
    uint32_t best = current_ >= 0 ? block_->sequence[current_] : 0;
    for (int i = 0; i < SWE1R_PICTURE_SLOTS; ++i) {
        if (block_->state[i] == SWE1R_SLOT_READY && int32_t(block_->sequence[i] - best) > 0) {
            newest = i;
            best = block_->sequence[i];
        }
    }
    if (newest >= 0 &&
        InterlockedCompareExchange(word(block_->state[newest]), SWE1R_SLOT_READING, SWE1R_SLOT_READY) == SWE1R_SLOT_READY) {
        if (current_ >= 0) retiring_[current_] = true;
        current_ = newest;
        tookNewer_ = true;
        if (!logged_) {
            logf("picture: EP1ReTraced's first frame\n");
            logged_ = true;
        }
    }
    return current_ >= 0 ? views_[current_] : nullptr;
}

ID3D11ShaderResourceView* Picture::depth(float params[4]) const {
    if (current_ < 0 || !block_ || block_->depthParams[current_][0] <= 0.0f) return nullptr;
    for (int i = 0; i < 4; ++i) params[i] = block_->depthParams[current_][i];
    return depthViews_[current_];
}

UINT Picture::gameSide() const {
    if (!block_ || producerGone()) return 0;
    return block_->gameSide > 10000 ? 10000 : block_->gameSide;
}

void Picture::drawn(ID3D11DeviceContext* context) {
    if (current_ < 0 || !done_[current_]) return;
    context->End(done_[current_]);
    queried_[current_] = true;
    ++block_->shown;
}

void Picture::giveHandles() {
    // The game's process does not let others take handles out of it, so they are copied into
    // EP1ReTraced's; tried again a second later when that fails.
    const DWORD producer = block_->producerProcess;
    if (!producer || producer == block_->handlesFor || !handles_[0]) return;
    if (producer == failedProducer_ && GetTickCount() - failedAt_ < 1000) return;
    HANDLE target = OpenProcess(PROCESS_DUP_HANDLE, FALSE, producer);
    bool ok = target != nullptr;
    for (int i = 0; i < SWE1R_PICTURE_SLOTS && ok; ++i) {
        HANDLE theirs = nullptr, theirDepth = nullptr, theirOverlay = nullptr;
        ok = DuplicateHandle(GetCurrentProcess(), handles_[i], target, &theirs, 0, FALSE, DUPLICATE_SAME_ACCESS) != 0 &&
             DuplicateHandle(GetCurrentProcess(), depthHandles_[i], target, &theirDepth, 0, FALSE, DUPLICATE_SAME_ACCESS) != 0 &&
             DuplicateHandle(GetCurrentProcess(), overlayHandles_[i], target, &theirOverlay, 0, FALSE, DUPLICATE_SAME_ACCESS) != 0;
        block_->textures[i] = uint64_t(uintptr_t(theirs));
        block_->depthTextures[i] = uint64_t(uintptr_t(theirDepth));
        block_->overlayTextures[i] = uint64_t(uintptr_t(theirOverlay));
    }
    for (int i = 0; i < SWE1R_CAPTURE_SLOTS && ok; ++i) {
        HANDLE theirs = nullptr;
        ok = DuplicateHandle(GetCurrentProcess(), captureHandles_[i], target, &theirs, 0, FALSE, DUPLICATE_SAME_ACCESS) != 0;
        block_->captureTextures[i] = uint64_t(uintptr_t(theirs));
    }
    if (target) CloseHandle(target);
    if (!ok) {
        if (producer != failedProducer_) logf("picture: could not give EP1ReTraced (%lu) the textures (%lu)\n", producer, GetLastError());
        failedProducer_ = producer;
        failedAt_ = GetTickCount();
        return;
    }
    MemoryBarrier();
    block_->handlesFor = producer;
    logf("picture: textures given to EP1ReTraced (%lu)\n", producer);
}

void Picture::takeBackHandles() {
    const DWORD producer = block_->handlesFor;
    HANDLE target = producer ? OpenProcess(PROCESS_DUP_HANDLE, FALSE, producer) : nullptr;
    auto take = [&](uint64_t& field) {
        const uint64_t handle = uint64_t(InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&field), 0));
        if (handle && target) DuplicateHandle(target, HANDLE(uintptr_t(handle)), nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    };
    for (int i = 0; i < SWE1R_PICTURE_SLOTS; ++i) {
        take(block_->textures[i]);
        take(block_->depthTextures[i]);
        take(block_->overlayTextures[i]);
    }
    for (int i = 0; i < SWE1R_CAPTURE_SLOTS; ++i) take(block_->captureTextures[i]);
    if (target) CloseHandle(target);
}

void Picture::endFrame(ID3D11DeviceContext* context) {
    if (!block_) return;
    block_->consumerAlive = GetTickCount();
    // An EP1ReTraced that has exited (not one that is only slow): forgotten, so that no handle is ever
    // copied to its process id again (another process may get it).
    static DWORD checkedAt = 0;
    if (block_->producerProcess && producerGone() && GetTickCount() - checkedAt > 1000) {
        checkedAt = GetTickCount();
        HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, block_->producerProcess);
        const bool exited = !process || WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
        if (process) CloseHandle(process);
        if (exited) {
            logf("picture: EP1ReTraced (%lu) has exited\n", block_->producerProcess);
            block_->producerProcess = 0;
            block_->handlesFor = 0;
        }
    }
    giveHandles();
    // EP1ReTraced gone (or never there): what it was writing is lost; its slots are free again.
    const bool gone = producerGone();
    for (int i = 0; i < SWE1R_CAPTURE_SLOTS; ++i) {
        // Frames for EP1ReTraced's recording the GPU has drawn: EP1ReTraced may take them.
        if (capturing_[i] && context->GetData(captureDone_[i], nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
            capturing_[i] = false;
            block_->captureSequence[i] = ++captureSequence_;
            MemoryBarrier();
            InterlockedExchange(word(block_->captureState[i]), SWE1R_SLOT_READY);
        }
        if (gone) InterlockedCompareExchange(word(block_->captureState[i]), SWE1R_SLOT_FREE, SWE1R_SLOT_READING);
    }
    for (int i = 0; i < SWE1R_PICTURE_SLOTS; ++i) {
        if (gone) InterlockedCompareExchange(word(block_->state[i]), SWE1R_SLOT_FREE, SWE1R_SLOT_WRITING);
        if (!retiring_[i]) continue;
        if (queried_[i] && context->GetData(done_[i], nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
        retiring_[i] = queried_[i] = false;
        InterlockedExchange(word(block_->state[i]), SWE1R_SLOT_FREE);
    }
}

bool Picture::tracerPresents() const {
    return block_ && block_->tracerPresents && !producerGone() && captureTargets_[0] && block_->handlesFor != 0;
}

void Picture::finishCapture(ID3D11DeviceContext* context, int slot) {
    if (slot < 0 || !block_ || !capturing_[slot]) return;
    // (EP1ReTraced shows it: the copy waited for, a fraction of a millisecond, so that the frame is
    // EP1ReTraced's before the game's next frame begins; at most 20 ms)
    context->Flush();
    LARGE_INTEGER start, now, frequency;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start);
    while (context->GetData(captureDone_[slot], nullptr, 0, 0) != S_OK) {
        QueryPerformanceCounter(&now);
        if (double(now.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart) > 20.0) return; // (endFrame then)
        SwitchToThread();
    }
    capturing_[slot] = false;
    block_->captureSequence[slot] = ++captureSequence_;
    MemoryBarrier();
    InterlockedExchange(word(block_->captureState[slot]), SWE1R_SLOT_READY);
}

ID3D11RenderTargetView* Picture::beginCapture(int& slot) {
    slot = -1;
    if (!block_ || !(block_->captureWanted || block_->tracerPresents) || producerGone() || !captureTargets_[0] ||
        block_->handlesFor == 0)
        return nullptr;
    // A FREE one, else the oldest READY one EP1ReTraced has not taken, but never the newest READY one of
    // its kind: that is the frame EP1ReTraced takes next (reused at the display's rate while EP1ReTraced holds
    // the others, photo mode at 240 Hz, it was overwritten before EP1ReTraced could take it). None: this
    // frame not copied.
    for (int i = 0; i < SWE1R_CAPTURE_SLOTS && slot < 0; ++i)
        if (block_->captureState[i] == SWE1R_SLOT_FREE &&
            InterlockedCompareExchange(word(block_->captureState[i]), SWE1R_SLOT_WRITING, SWE1R_SLOT_FREE) == SWE1R_SLOT_FREE)
            slot = i;
    if (slot < 0) {
        int newest[2] = {-1, -1};
        for (int i = 0; i < SWE1R_CAPTURE_SLOTS; ++i) {
            if (block_->captureState[i] != SWE1R_SLOT_READY) continue;
            int& n = newest[block_->captureKind[i] ? 1 : 0];
            if (n < 0 || int32_t(block_->captureSequence[i] - block_->captureSequence[n]) > 0) n = i;
        }
        int oldest = -1;
        for (int i = 0; i < SWE1R_CAPTURE_SLOTS; ++i) {
            if (block_->captureState[i] != SWE1R_SLOT_READY || i == newest[0] || i == newest[1]) continue;
            if (oldest < 0 || int32_t(block_->captureSequence[i] - block_->captureSequence[oldest]) < 0) oldest = i;
        }
        if (oldest >= 0 &&
            InterlockedCompareExchange(word(block_->captureState[oldest]), SWE1R_SLOT_WRITING, SWE1R_SLOT_READY) == SWE1R_SLOT_READY)
            slot = oldest;
    }
    return slot >= 0 ? captureTargets_[slot] : nullptr;
}

void Picture::endCapture(ID3D11DeviceContext* context, int slot, int kind) {
    if (slot < 0 || !block_) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    block_->captureTime[slot] = now.QuadPart;
    block_->captureKind[slot] = kind ? 1u : 0u; // (before READY, with the sequence: see endFrame)
    block_->captureUnder[slot] = current_ >= 0 ? block_->sequence[current_] : 0u; // (the picture this frame took)
    context->End(captureDone_[slot]);
    capturing_[slot] = true;
}
