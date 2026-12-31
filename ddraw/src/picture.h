// EP1ReTraced's picture (swe1r_picture.h): the shared textures it copies its frames into and the
// block of shared memory that hands them over, made here at the back buffer's size.
#pragma once

#include "common.h"

#include <d3d11_1.h>

#include "swe1r_picture.h"

#include <string>

class Picture {
public:
    // The textures at this size (again: a new generation); the shared memory the first time.
    // format: the pictures' (DXGI_FORMAT_R8G8B8A8_UNORM, or R16G16B16A16_FLOAT for HDR).
    void create(ID3D11Device* device, ID3D11DeviceContext* context, UINT width, UINT height,
                DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM);
    // Another block than the game's (a recording's player), before create.
    void setName(const char* name) { name_ = name; }
    // The recording's frame the picture acquire() gave is of (Swe1rPicture::slotFrame; 0 = none).
    uint32_t currentFrame() const { return current_ >= 0 && block_ ? block_->slotFrame[current_] : 0u; }
    // Whether acquire() took a newer picture since the last call (then reset).
    bool tookNewer() {
        const bool took = tookNewer_;
        tookNewer_ = false;
        return took;
    }
    // The newest picture EP1ReTraced finished (kept until a newer one is), or null: none yet, or
    // EP1ReTraced is not running.
    ID3D11ShaderResourceView* acquire();
    // Waits (at most maxMs, while EP1ReTraced asks for it, waitForPicture, and is there) until the
    // picture shown is one EP1ReTraced made from the game's frame (Swe1rBridge::frame) or a later one,
    // taking each newer picture as it comes (EP1ReTraced makes the next once the last is taken).
    // Returns how long it waited (ms).
    double waitForPictureOf(uint32_t frame, double maxMs);
    // The depth that came with the picture acquire() gave, and how to read it ({a, near, scale, 0}:
    // the view depth in game units is near * a / (a - d) / scale); null when it has none.
    ID3D11ShaderResourceView* depth(float params[4]) const;
    // EP1ReTraced's UI that came with it (premultiplied), to draw over everything; null when none.
    ID3D11ShaderResourceView* overlay() const { return current_ >= 0 && !producerGone() ? overlayViews_[current_] : nullptr; }
    // After the draw that used acquire()'s picture: its GPU work is tracked from there.
    void drawn(ID3D11DeviceContext* context);
    // Once per game frame (at Flip): pictures the GPU is done with go back to EP1ReTraced.
    void endFrame(ID3D11DeviceContext* context);
    Swe1rPicture* block() const { return block_; }
    // How much of the picture (percent of its width, from the right) EP1ReTraced asks to show as the
    // game draws without it (0 when EP1ReTraced is not there).
    // (in ten-thousandths, 0..10000; and from which side, and the line between: picture pixels)
    UINT gameSide() const;
    bool gameSideLeft() const { return block_ && block_->gameSideLeft != 0; }
    UINT dividerPixels() const { return block_ ? (block_->dividerPixels > 64 ? 64 : block_->dividerPixels) : 2; }
    // Recording (EP1ReTraced asks for the frames shown): a free capture texture to draw this frame into
    // (as shown, before EP1ReTraced's overlay), or null; then endCapture with its slot and what it holds
    // (Swe1rPicture::captureKind: 0 EP1ReTraced's picture or the frame as shown, 1 the game's own).
    ID3D11RenderTargetView* beginCapture(int& slot);
    void endCapture(ID3D11DeviceContext* context, int slot, int kind = 0);
    // EP1ReTraced shows the game's frames in its own window (Swe1rPicture::tracerPresents), and is there:
    // every frame into a capture slot, finished with finishCapture, nothing presented here.
    bool tracerPresents() const;
    // A capture's copy waited for and the slot made READY now (not at a later endFrame).
    void finishCapture(ID3D11DeviceContext* context, int slot);
    // EP1ReTraced records the game's own picture too (a second file): frames of both kinds wanted.
    bool captureBoth() const { return block_ && block_->captureWanted && block_->captureBoth && !producerGone(); }
    // EP1ReTraced asks for frames in step with it (Swe1rPicture::waitForPicture 2), and is there.
    bool inStep() const { return block_ && views_[0] && block_->waitForPicture == 2 && !producerGone(); }
    // EP1ReTraced has not finished a frame for a while (quit, crashed, or not started).
    bool producerGone() const;

private:
    void releaseTextures();
    // The textures' handles into EP1ReTraced's process, when it asks (a new EP1ReTraced or generation).
    void giveHandles();
    // The handles copied into EP1ReTraced that it has not taken (imported): closed in its process (each
    // block field taken by an exchange, by EP1ReTraced or here: closed once). Before new textures.
    void takeBackHandles();

    HANDLE mapping_ = nullptr;
    Swe1rPicture* block_ = nullptr;
    ID3D11Texture2D* textures_[SWE1R_PICTURE_SLOTS]{};
    ID3D11ShaderResourceView* views_[SWE1R_PICTURE_SLOTS]{};
    HANDLE handles_[SWE1R_PICTURE_SLOTS]{};
    ID3D11Texture2D* depthTextures_[SWE1R_PICTURE_SLOTS]{};
    ID3D11ShaderResourceView* depthViews_[SWE1R_PICTURE_SLOTS]{};
    HANDLE depthHandles_[SWE1R_PICTURE_SLOTS]{};
    ID3D11Texture2D* overlayTextures_[SWE1R_PICTURE_SLOTS]{};
    ID3D11ShaderResourceView* overlayViews_[SWE1R_PICTURE_SLOTS]{};
    HANDLE overlayHandles_[SWE1R_PICTURE_SLOTS]{};
    ID3D11Texture2D* captureTextures_[SWE1R_CAPTURE_SLOTS]{};
    ID3D11RenderTargetView* captureTargets_[SWE1R_CAPTURE_SLOTS]{};
    HANDLE captureHandles_[SWE1R_CAPTURE_SLOTS]{};
    ID3D11Query* captureDone_[SWE1R_CAPTURE_SLOTS]{}; // after the draw into it
    bool capturing_[SWE1R_CAPTURE_SLOTS]{};           // WRITING, waiting for the GPU
    uint32_t captureSequence_ = 0;
    ID3D11Query* done_[SWE1R_PICTURE_SLOTS]{}; // after the last draw that read the slot
    bool queried_[SWE1R_PICTURE_SLOTS]{};
    bool retiring_[SWE1R_PICTURE_SLOTS]{}; // READING, no longer shown, waiting for the GPU
    int current_ = -1;                     // the slot being shown (READING)
    bool logged_ = false;
    bool tookNewer_ = false; // (tookNewer)
    std::string name_ = SWE1R_PICTURE_NAME;
    DWORD failedProducer_ = 0, failedAt_ = 0;
};
