// The Direct3D 11 side: the game's back buffer is a render target at its resolution (with a depth
// buffer), its draws (pre-transformed triangles) go there with Direct3D 6's fixed-function states
// emulated in a shader, and a flip scales it onto the window's swap chain.
#pragma once

#include "common.h"
#include "picture.h"
#include "input.h"

#include <d3d11_1.h>
#include <vector>

struct Surface;

class Renderer {
public:
    // The window and the game's resolution (the back buffer's size).
    bool init(HWND window, UINT width, UINT height);
    bool ready() const { return device_ != nullptr; }
    // A new display mode: the back buffer at that size.
    void resize(UINT width, UINT height);
    UINT width() const { return width_; }
    UINT height() const { return height_; }
    HWND window() const { return window_; }

    // Direct3D 6 state.
    void setRenderState(DWORD state, DWORD value);
    DWORD renderState(DWORD state) const { return state < 256 ? renderStates_[state] : 0; }
    void setTextureStageState(DWORD stage, DWORD type, DWORD value);
    DWORD textureStageState(DWORD stage, DWORD type) const { return stage == 0 && type < 32 ? stageStates_[type] : 0; }
    void setTexture(Surface* texture) { texture_ = texture; }
    Surface* texture() const { return texture_; }
    void setViewport(const D3DVIEWPORT2& viewport);

    // Draws (vertices with the game's FVF; D3DFVF_XYZRHW | DIFFUSE | SPECULAR | TEX1 or less).
    void draw(D3DPRIMITIVETYPE type, DWORD fvf, const void* vertices, DWORD vertexCount, const WORD* indices,
              DWORD indexCount);
    // Viewport clears (D3DCLEAR_TARGET / ZBUFFER), rectangles in back buffer pixels.
    void clear(DWORD count, const D3DRECT* rects, DWORD flags, DWORD color, float z);
    // A colour fill of part of the back buffer (DirectDraw Blt), RGB 0..255.
    void fill(const RECT* rect, BYTE r, BYTE g, BYTE b);
    // Shows the back buffer (Flip).
    void present();
    // Both pictures in one frame (the comparison, recording both): the game draws its 3D view twice
    // (game.cpp, hookRenderView), the draws in between said to be for one of them; the rest (its HUD) is
    // for both. Only in a frame held (in step): false otherwise, the view then drawn once.
    enum DrawFor : uint8_t { ForBoth, ForOriginal, ForTracer };
    bool beginTogether();
    void drawingFor(DrawFor which) { drawFor_ = which; }

    // The back buffer's pixels for the CPU (Lock), as 16-bit 565, and back (Unlock).
    void readBack(uint16_t* pixels, UINT pitch);
    void writeBack(const uint16_t* pixels, UINT pitch, const RECT* rect);
    // How many times the back buffer's colour was changed (drawn, cleared, filled, blitted, written; held
    // calls counted when made): a surface whose pixels were read or written at the same count still has them
    // (a movie's frames, locked each: no read back of the whole frame).
    uint64_t colourChanges() const { return colourChanges_; }
    // An RGBA picture drawn onto part of the back buffer (Blt from a CPU surface).
    void blit(const uint32_t* rgba, UINT width, UINT height, const RECT& src, const RECT& dst);
    // The depth buffer for the CPU (Lock of the Z buffer), as 16-bit values.
    void readDepth(uint16_t* pixels, UINT pitch);

    // A texture's GPU copy (created or refreshed from its CPU pixels when they changed).
    ID3D11ShaderResourceView* textureView(Surface* surface);

    // Playing a recording (replay.cpp; before init): no game, no EP1ReTraced, nothing recorded.
    // With a picture: EP1ReTraced's (its block named so) under the recording's frames, as in the game.
    void setReplay(bool replay, const char* pictureName = nullptr) {
        replay_ = replay;
        replayPicture_ = pictureName != nullptr;
        if (pictureName) picture_.setName(pictureName);
    }
    Picture& picture() { return picture_; }
    // The pictures done with go back to EP1ReTraced (and its textures to it, when it asks).
    void endPictureFrame() { picture_.endFrame(context_); }
    // The back buffer onto the window (a recording's frame).
    void presentReplay();
    // The back buffer as a 24-bit BMP.
    bool saveBackBuffer(const char* path);
    // The frame's pixels into a file or a pipe, top row first, 4 bytes each: R8G8B8A8, or in HDR
    // R10G10B10A2 as HDR10 shows it (PQ, BT.2020).
    bool exportFrame(HANDLE file);
    bool hdr() const { return hdr_; }

private:
    // The game's side of init: EP1ReTraced's picture, the settings files, the input block.
    void setUpGameSide();
    // While recording: a renderer call into this frame's commands (the frame's first preceded by
    // every state), the texture drawn with.
    void recordCommand(uint32_t op, const void* a = nullptr, size_t aSize = 0, const void* b = nullptr, size_t bSize = 0,
                       const void* c = nullptr, size_t cSize = 0);
    void recordTexture();
    uint64_t recordedTexture_ = ~0ull;
    DrawFor recordedFor_ = ForBoth; // (the last SWE1R_OP_FOR)
    bool drawRecordPending_ = false;
    // This frame is drawn by the game with its whole world for the recording, not shown; the
    // comparison's choice for it otherwise.
    bool hiddenFrame_ = false, originalShown_ = false;
    bool replay_ = false, replayPicture_ = false;
    bool createTargets();
    bool createShaders();
    // textureAlpha, textureKey: the texture drawn with has alpha, a source colour key.
    void applyState(bool textured, bool textureAlpha, bool textureKey);
    // A draw's converted vertices and index list onto the back buffer (now).
    void submitDraw(const void* vertices, UINT vertexBytes, const WORD* list, UINT indexCount, UINT topology,
                    ID3D11ShaderResourceView* view, bool textureAlpha, bool textureKey);
    void clearNow(DWORD count, const D3DRECT* rects, DWORD flags, DWORD color, float z);
    void fillNow(const RECT* rect, BYTE r, BYTE g, BYTE b);
    void blitNow(const uint32_t* rgba, UINT width, UINT height, const RECT& src, const RECT& dst);
    void writeBackNow(const uint16_t* pixels, UINT pitch, const RECT& from, const RECT& to);

    // Frames in step with EP1ReTraced (Swe1rPicture::waitForPicture 2): the game's calls of a frame are
    // held (converted, their textures as they were then), and at the flip, once EP1ReTraced's picture of
    // this very frame's state has come, drawn over it. Decided at a frame's first call (holding()):
    // only while EP1ReTraced draws the world. A read of the back buffer draws what is held at once, over
    // the picture there is (as when not in step), and the frame is not held further.
    struct HeldCall {
        enum Kind : uint8_t { State, Stage, Draw, Clear, Fill, Blit, Write } kind;
        bool textureAlpha = false, textureKey = false;
        DrawFor drawFor = ForBoth; // (states count for both whoever sets them: the game sends changes alone)
        DWORD a = 0, b = 0, c = 0, d = 0; // its numbers (see holdCall's callers)
        float z = 0.0f;
        RECT r1{}, r2{};
        size_t at = 0, bytes = 0, at2 = 0, bytes2 = 0; // its data in heldData_
        ID3D11ShaderResourceView* view = nullptr;      // (a reference of its own)
    };
    bool holding();
    size_t holdData(const void* data, size_t bytes);
    void hold(HeldCall& call);
    void drawHeld();
    // The held calls that are for this picture, from the states the frame began with.
    void playHeld(DrawFor which);
    DrawFor drawFor_ = ForBoth;
    bool together_ = false;        // this frame's 3D view was drawn twice
    bool togetherAsked_ = false;   // it was to be
    bool drawingOriginal_ = false; // its calls are being drawn for the game's own picture (nothing of EP1ReTraced's)
    std::vector<HeldCall> held_;
    std::vector<BYTE> heldData_;
    bool holding_ = false, holdDecided_ = false, drawingHeld_ = false;
    bool pictureWaited_ = false;
    // EP1ReTraced's window inside this one (it shows the frames): this one paints round it, not over it.
    void clipChildren(bool on);
    // In step: the state about to be handed over will have no picture of EP1ReTraced's shown (the game's own
    // world this frame), so EP1ReTraced need not draw it (Swe1rPicture::unusedStateFrame).
    void markUnusedState(bool unused);
    bool clipping_ = false; // the held frame's picture already waited for (background() waits no more)
    DWORD heldStates_[256]{}, heldStages_[32]{}; // the states at the frame's first held call
    uint32_t holdFrame_ = 1;                     // which frame is held (Surface::heldFrame)
    uint32_t heldEarly_ = 0;                     // frames drawn early (a back buffer read), for the log
    // EP1ReTraced's picture over the whole back buffer, once per frame before the game's first draw
    // (or right after it clears the back buffer); nothing when EP1ReTraced is not running.
    void background();
    // A picture drawn into a viewport of a target (src: its UV rectangle).
    // display: onto the window's swap chain (in HDR: from the frame's encoding to scRGB).
    void blitTo(ID3D11RenderTargetView* target, ID3D11ShaderResourceView* source, const D3D11_VIEWPORT& vp,
                const float src[4], float opacity = 1.0f, bool premultiplied = false, bool display = false);
    // HDR inside the game (EP1ReTraced asks for it, the window's display is in HDR): the frame in 16-bit
    // float (0..1 as in SDR, EP1ReTraced's highlights above), shown as scRGB at the paper white EP1ReTraced
    // gives. Checked once a frame; a change makes the frame and the pictures again.
    void updateHdr();
public:
    // A recording's player in HDR (--hdr): the frame and pictures in float whatever the display (with
    // EP1ReTraced's pictures or without), paper white at so many nits.
    void forceHdr(float paperWhite) {
        hdrAvailable_ = hdrForced_ = true;
        hdrScale_ = paperWhite / 80.0f;
        if (Swe1rPicture* block = picture_.block()) block->hdrWanted = 1;
        const bool replay = replay_;
        replay_ = false;
        updateHdr();
        replay_ = replay;
    }
private:
    DXGI_FORMAT colorFormat() const { return hdr_ ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM; }
    bool hdr_ = false, hdrAvailable_ = false, hdrForced_ = false;
    uint64_t colourChanges_ = 1;
    float hdrScale_ = 2.5f; // scRGB per frame unit: paper white / 80 nits
    // The swap chain in HDR: HDR10 (10-bit, PQ, BT.2020: as EP1ReTraced shows it on its own), or scRGB
    // (16-bit float, linear) with ep1-retraced\hdr_scrgb.txt.
    bool hdrScrgb_ = false;
    DWORD hdrChecked_ = 0;
    ID3D11PixelShader* blitHdrPs_ = nullptr;
    ID3D11Buffer* hdrConstants_ = nullptr;

    HWND window_ = nullptr;
    UINT width_ = 0, height_ = 0;
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext1* context_ = nullptr;
    IDXGISwapChain1* swapchain_ = nullptr;
    UINT swapFlags_ = 0; // DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING when the system allows it
    // Shows the frame: with vsync unless EP1ReTraced turned it off (then tearing when allowed).
    void presentFrame();
    ID3D11Texture2D* color_ = nullptr;          // the back buffer
    ID3D11RenderTargetView* colorView_ = nullptr;
    ID3D11ShaderResourceView* colorRead_ = nullptr;
    // The comparison (EP1ReTraced's menu): the latest frame drawn with EP1ReTraced and the latest the game
    // drew alone, both from the same frame (beginTogether) or, not in step, frames taking turns; shown
    // side by side.
    ID3D11Texture2D* compare_[2]{};
    ID3D11ShaderResourceView* compareRead_[2]{};
    bool compareHave_[2]{};
    bool originalFrame_ = false; // this frame the game draws its own world
    // EP1ReTraced's colour pickers: the pixel under the menu's cursor, a frame or two late (a few
    // 1 x 1 staging copies taking turns, read without waiting).
    void probeCursorColour();
    ID3D11Texture2D* probe_[3]{};
    bool probeUsed_[3]{};
    int probeIndex_ = 0;
    float splitCut_ = -1.0f; // the comparison shown this frame: where its left part ends (0..1), -1 = none
    bool splitGameLeft_ = false; // its left part is the game's own picture (else EP1ReTraced's)
    // No comparison: the picture shown this frame (the frame, or just after one, the last of the
    // right kind) and its texture (for the cursor's colour).
    ID3D11ShaderResourceView* shownRead_ = nullptr;
    ID3D11Texture2D* shownTexture_ = nullptr;
    // The comparison (splitCut_) into target, in vp: its two parts and the line between.
    void drawSplit(ID3D11RenderTargetView* target, const D3D11_VIEWPORT& vp, bool display);
    // EP1ReTraced's problem (game::tracerProblem), if any, written over the frame's top left for 20 seconds.
    void drawNotice(ID3D11RenderTargetView* target, const D3D11_VIEWPORT& vp);
    std::string noticeText_;
    DWORD noticeSince_ = 0;
    ID3D11Texture2D* noticeTexture_ = nullptr;
    ID3D11ShaderResourceView* noticeView_ = nullptr;
    UINT noticeWidth_ = 0, noticeHeight_ = 0;
    ID3D11Texture2D* depth_ = nullptr;
    ID3D11DepthStencilView* depthView_ = nullptr;
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* ps_ = nullptr;
    ID3D11InputLayout* layout_ = nullptr;
    ID3D11VertexShader* blitVs_ = nullptr;
    ID3D11PixelShader* blitPs_ = nullptr;
    ID3D11Buffer* vertices_ = nullptr;
    ID3D11Buffer* indices_ = nullptr;
    ID3D11Buffer* constants_ = nullptr;
    ID3D11SamplerState* linearClamp_ = nullptr;

    DWORD renderStates_[256]{};
    DWORD stageStates_[32]{};
    Surface* texture_ = nullptr;
    D3DVIEWPORT2 viewport_{};
    Picture picture_;
    // ep1-retraced\picture_inset.txt: EP1ReTraced's picture in a corner over the game instead of under it
    // (a test of the hand-over while the game still draws its whole world).
    bool inset_ = false;
    // ep1-retraced\picture_blend.txt: the game keeps its world and EP1ReTraced's picture is drawn at half
    // strength over the whole frame (to see how the two line up).
    bool blend_ = false;
    // Photo mode: the game stands still (this does not return) while EP1ReTraced's picture alone is
    // shown, until P again.
    void photoLoop();
    // The recording's mark over the picture (vp: where it is in the window), while recording.
    void recordingDot(ID3D11RenderTargetView* target, const D3D11_VIEWPORT& vp);
    // A session capture going on (Alt+L) said to EP1ReTraced, for its indicator: every frame.
    void tellSessionCapture();
    // The swap chain's back buffer and a view of it; false (said once) when the GPU was lost.
    bool backBuffer(ID3D11Texture2D*& back, ID3D11RenderTargetView*& view);
    void deviceLost();
    bool backgroundDone_ = false; // this frame
    // Frame pacing, once per shown frame: the game's frame time, how old EP1ReTraced's picture is and
    // how often none newer came, smoothed into the picture block (EP1ReTraced's stats) and summed up in
    // the log every few seconds.
    void measurePacing(bool held); // held: this frame was in step (drawn over its own picture)
    LONGLONG lastPresent_ = 0;
    double frameWaitMs_ = 0.0; // this frame's wait for EP1ReTraced's picture
    struct Pacing {
        uint32_t frames = 0, pictured = 0, repeats = 0, maxAge = 0, held = 0;
        double frameMs = 0.0, maxFrameMs = 0.0, ages = 0.0, waitMs = 0.0;
        LONGLONG since = 0;
    } pacing_;
};

extern Renderer g_renderer;
