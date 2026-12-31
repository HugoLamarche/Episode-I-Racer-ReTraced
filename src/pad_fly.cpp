#include "pad_fly.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>

namespace {

float axis(SDL_Gamepad* pad, SDL_GamepadAxis a) { return std::clamp(float(SDL_GetGamepadAxis(pad, a)) / 32767.0f, -1.0f, 1.0f); }

// A stick (x, y) past a round deadzone, its travel from there to the power curve.
void shape(float& x, float& y, float deadzone, float curve) {
    const float length = std::sqrt(x * x + y * y);
    if (length <= deadzone) {
        x = y = 0.0f;
        return;
    }
    const float travel = std::min((length - deadzone) / (1.0f - deadzone), 1.0f);
    const float scale = std::pow(travel, curve) / length;
    x *= scale;
    y *= scale;
}

} // namespace

std::vector<std::pair<std::string, std::string>> PadFly::connectedPads() {
    std::vector<std::pair<std::string, std::string>> pads;
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; ++i) {
            char guid[33] = {};
            SDL_GUIDToString(SDL_GetGamepadGUIDForID(ids[i]), guid, sizeof(guid));
            const char* name = SDL_GetGamepadNameForID(ids[i]);
            pads.push_back({guid, name ? name : "controller"});
        }
        SDL_free(ids);
    }
    return pads;
}

std::string PadFly::openGuid() const {
    if (!pad_) return {};
    char guid[33] = {};
    SDL_GUIDToString(SDL_GetGamepadGUIDForID(SDL_GetGamepadID(pad_)), guid, sizeof(guid));
    return guid;
}

const char* PadFly::name() const {
    const char* n = pad_ ? SDL_GetGamepadName(pad_) : nullptr;
    return n ? n : "controller";
}

void PadFly::update(float dt, bool active) {
    if (pad_ && !SDL_GamepadConnected(pad_)) {
        SDL_CloseGamepad(pad_);
        pad_ = nullptr;
    }
    static int lookFor = 0;
    // (about twice a second: none open, or not the one chosen while it is there)
    if (--lookFor <= 0 && (!pad_ || (!chosen.empty() && openGuid() != chosen))) {
        lookFor = 30;
        int count = 0;
        if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
            SDL_JoystickID want = count > 0 ? ids[0] : 0;
            for (int i = 0; i < count; ++i) {
                char guid[33] = {};
                SDL_GUIDToString(SDL_GetGamepadGUIDForID(ids[i]), guid, sizeof(guid));
                if (!chosen.empty() && chosen == guid) want = ids[i];
            }
            if (want && (!pad_ || SDL_GetGamepadID(pad_) != want)) {
                if (pad_) SDL_CloseGamepad(pad_);
                pad_ = SDL_OpenGamepad(want);
            }
            SDL_free(ids);
        }
    }

    float target[3] = {0.0f, 0.0f, 0.0f}, look[2] = {0.0f, 0.0f}, speed = 0.0f, zoomTarget = 0.0f, speedTarget = 0.0f;
    if (pad_ && active) {
        float lx = axis(pad_, SDL_GAMEPAD_AXIS_LEFTX), ly = axis(pad_, SDL_GAMEPAD_AXIS_LEFTY);
        float rx = axis(pad_, SDL_GAMEPAD_AXIS_RIGHTX), ry = axis(pad_, SDL_GAMEPAD_AXIS_RIGHTY);
        shape(lx, ly, deadzone, curve);
        shape(rx, ry, deadzone, curve);
        target[0] = -ly; // (the stick's y is down)
        target[1] = lx;
        target[2] = float(SDL_GetGamepadButton(pad_, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) -
                    float(SDL_GetGamepadButton(pad_, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER));
        look[0] = rx * lookSpeed;
        look[1] = (invertY ? ry : -ry) * lookSpeed;
        auto trigger = [&](SDL_GamepadAxis a) { return std::clamp((axis(pad_, a) - 0.05f) / 0.95f, 0.0f, 1.0f); };
        speed = 2.0f * (trigger(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) - trigger(SDL_GAMEPAD_AXIS_LEFT_TRIGGER)); // 2^2 = 4x
        speedTarget = float(SDL_GetGamepadButton(pad_, SDL_GAMEPAD_BUTTON_DPAD_UP)) -
                      float(SDL_GetGamepadButton(pad_, SDL_GAMEPAD_BUTTON_DPAD_DOWN));
        zoomTarget = float(SDL_GetGamepadButton(pad_, SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) -
                     float(SDL_GetGamepadButton(pad_, SDL_GAMEPAD_BUTTON_DPAD_LEFT));
    }

    // Eased: each rate goes a share of the way to its target, the same share per second whatever
    // the frame rate.
    const float ease = smoothing > 0.0f ? 1.0f - std::exp(-dt / smoothing) : 1.0f;
    for (int i = 0; i < 3; ++i) moveRate_[i] += (target[i] - moveRate_[i]) * ease;
    for (int i = 0; i < 2; ++i) lookRate_[i] += (look[i] - lookRate_[i]) * ease;
    speedLog_ += (speed - speedLog_) * ease;
    zoomRate_ += (zoomTarget - zoomRate_) * ease;
    zoom = std::fabs(zoomRate_) < 1e-4f ? 0.0f : zoomRate_;
    speedChangeRate_ += (speedTarget - speedChangeRate_) * ease;
    speedChange = std::fabs(speedChangeRate_) < 1e-4f ? 0.0f : speedChangeRate_;
    for (int i = 0; i < 3; ++i) move[i] = std::fabs(moveRate_[i]) < 1e-4f ? 0.0f : moveRate_[i];
    yaw = lookRate_[0] * dt;
    pitch = lookRate_[1] * dt;
    speedFactor = std::exp2(speedLog_);
}
