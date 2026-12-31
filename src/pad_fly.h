#pragma once

// Free fly with a game controller (SDL gamepad, the first one connected): the left stick moves
// along the view and sideways, the right stick looks, RB / LB rise and sink, the triggers change
// the speed gradually (RT up to 4x, LT down to 1/4, like Shift / Ctrl), the D-pad's up / down
// held change the fly speed (like the wheel), its left / right held narrow / widen the field of view.
// Eased in and out (smoothing) for smooth recordings.

#include <string>
#include <utility>
#include <vector>

struct SDL_Gamepad;

class PadFly {
public:
    // The settings (the menu's, kept in the client settings).
    float lookSpeed = 1.8f;  // radians per second, the right stick all the way
    float smoothing = 0.25f; // seconds to ease into a stick's change (0: none)
    float curve = 2.0f;      // response: the stick's travel to this power (1: linear)
    bool invertY = false;
    float deadzone = 0.12f;
    // Which controller (its SDL GUID as text; empty: the first one connected). When it is not there, the
    // first one is used meanwhile.
    std::string chosen;
    // The controllers connected: GUID, name.
    static std::vector<std::pair<std::string, std::string>> connectedPads();
    std::string openGuid() const; // the one open's

    // Once per frame. active: the controller flies the camera now (else it eases to a stop). Opens
    // or closes the controller as it comes and goes.
    void update(float dt, bool active);

    bool connected() const { return pad_ != nullptr; }
    SDL_Gamepad* gamepad() const { return pad_; }
    const char* name() const;
    // This frame, eased: move (forward, right, up) -1..1 each, look (yaw, pitch) in radians,
    // the speed factor from the triggers, the D-pad's fly speed change (-1 slower .. 1 faster).
    float move[3] = {0.0f, 0.0f, 0.0f};
    float yaw = 0.0f, pitch = 0.0f;
    float speedFactor = 1.0f;
    float speedChange = 0.0f;
    float zoom = 0.0f; // the field of view's change, -1 (narrower) .. 1 (wider), eased

private:
    SDL_Gamepad* pad_ = nullptr;
    float moveRate_[3] = {0.0f, 0.0f, 0.0f};
    float lookRate_[2] = {0.0f, 0.0f};
    float speedLog_ = 0.0f;
    float zoomRate_ = 0.0f;
    float speedChangeRate_ = 0.0f;
};
