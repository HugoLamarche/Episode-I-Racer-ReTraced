#include "pad_link.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

// The DualSense's effects report as SDL takes it (SDL_SendGamepadEffect: its hidapi PS5 driver's
// DS5EffectsState_t): which parts are set, and each trigger's effect (11 bytes: a mode, its parameters).
struct DualSenseEffects {
    uint8_t enableBits1, enableBits2;
    uint8_t rumbleRight, rumbleLeft;
    uint8_t headphoneVolume, speakerVolume, microphoneVolume, audioEnableBits;
    uint8_t micLightMode, audioMuteBits;
    uint8_t rightTrigger[11];
    uint8_t leftTrigger[11];
    uint8_t unknown1[6];
    uint8_t enableBits3;
    uint8_t unknown2[2];
    uint8_t ledAnim, ledBrightness, padLights, ledRed, ledGreen, ledBlue;
};
static_assert(sizeof(DualSenseEffects) == 47, "the DualSense effects report's layout");

// A trigger's effect: off, or resistance from a point of its travel on (start 0..255 of the travel, strength
// 0..255; mode 1).
void triggerEffect(uint8_t* out, int strength, int start = 0) {
    std::memset(out, 0, 11);
    if (strength <= 0) {
        out[0] = 0x05; // (off)
        return;
    }
    out[0] = 0x01;
    out[1] = uint8_t(std::clamp(start, 0, 255));
    out[2] = uint8_t(std::clamp(strength, 0, 255));
}

// A trigger's effect: a vibration over its whole travel (amplitude 1..8, frequency in Hz: mode 0x26, its ten
// zones as bits, each zone's amplitude less one in three bits, the frequency).
void vibrationEffect(uint8_t* out, int amplitude, int hz) {
    std::memset(out, 0, 11);
    const uint32_t force = uint32_t(std::clamp(amplitude, 1, 8) - 1);
    uint32_t zones = 0;
    for (int z = 0; z < 10; ++z) zones |= force << (3 * z);
    out[0] = 0x26;
    out[1] = 0xff;
    out[2] = 0x03;
    for (int i = 0; i < 4; ++i) out[3 + i] = uint8_t(zones >> (8 * i));
    out[9] = uint8_t(std::clamp(hz, 1, 255));
}

// The boost's kick: two taps (0..90 ms, 150..240 ms), then nothing.
bool pulseOn(uint64_t ms) { return ms < 90 || (ms >= 150 && ms < 240); }

const char* const ActionNames[PadLink::Actions] = {"Thrust", "Brake", "Boost", "Repair", "Slide", "Special (taunt)", "Camera",
                                                "Look back", "Roll left", "Roll right", "Game menu (Escape)", "Headlights on / off"};
const char* const ActionKeys[PadLink::Actions] = {"padThrust", "padBrake", "padBoost", "padRepair", "padSlide", "padSpecial",
                                               "padCamera", "padLookBack", "padRollLeft", "padRollRight", "padMenu", "padHeadlight"};
const char* const AnalogNames[PadLink::Analogs] = {"Turn", "Pitch (nose)", "Roll (tilt)", "Throttle", "Brake"};
const char* const AnalogKeys[PadLink::Analogs] = {"padAxisTurn", "padAxisPitch", "padAxisRoll", "padAxisThrottle", "padAxisBrake"};
const char* const FfbNames[SWE1R_FFB_CATEGORIES] = {"Collisions", "Damage", "Terrain", "Pod actions", "G-forces", "Engine rumble",
                                                     "Auto-centring", "Other"};
const char* const FfbKeys[SWE1R_FFB_CATEGORIES] = {"ffbCollisions", "ffbDamage", "ffbTerrain", "ffbPodActions", "ffbGForces",
                                                    "ffbEngine", "ffbAutoCenter", "ffbOther"};

} // namespace

PadLink::~PadLink() { closeHaptics(); }

void PadLink::shutdown(Swe1rPicture* block) {
    stop();
    closeHaptics();
    if (block) {
        // (the game told: no controller now, nothing held)
        block->padButtons = 0;
        block->padConnected = 0;
    }
}

// The DualSense's own sound device (on USB only): four channels, the last two its actuators (left,
// right). Opened once a DualSense is there and the haptics are on; tried again now and then.
void PadLink::openHaptics() {
    if (haptics_) return;
    const uint64_t ms = SDL_GetTicks();
    if (hapticsTriedMs_ && ms - hapticsTriedMs_ < 3000) return;
    hapticsTriedMs_ = ms;
    if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) return;
    int count = 0;
    SDL_AudioDeviceID found = 0;
    if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&count)) {
        for (int i = 0; i < count && !found; ++i) {
            const char* name = SDL_GetAudioDeviceName(ids[i]);
            if (name && (std::strstr(name, "DualSense") || std::strstr(name, "Wireless Controller"))) found = ids[i];
        }
        SDL_free(ids);
    }
    noHapticsDevice_ = !found;
    if (!found) return;
    const SDL_AudioSpec spec{SDL_AUDIO_F32, 4, 48000};
    haptics_ = SDL_OpenAudioDeviceStream(found, &spec, fillHaptics, this);
    if (!haptics_) {
        SDL_Log("PadLink: the DualSense's haptics could not be opened: %s", SDL_GetError());
        return;
    }
    SDL_ResumeAudioStreamDevice(haptics_);
    SDL_Log("PadLink: the DualSense's haptics on %s", SDL_GetAudioDeviceName(found));
}

void PadLink::closeHaptics() {
    if (haptics_) SDL_DestroyAudioStream(haptics_);
    haptics_ = nullptr;
    std::lock_guard<std::mutex> lock(voicesLock_);
    for (Voice& v : voices_) v = Voice();
}

std::string PadLink::hapticsState() const {
    if (haptics_) return "playing on the DualSense";
    if (noHapticsDevice_) return "no DualSense sound device: it needs the USB cable";
    return "off";
}

// The haptics' sound, as SDL asks for it: each voice a sine at its frequency, its level gliding to the
// DLL's (about 10 ms), on the actuator of its side more than the other; the first two channels silent.
void PadLink::fillHaptics(void* self, SDL_AudioStream* stream, int additional, int) {
    PadLink* p = static_cast<PadLink*>(self);
    const int frames = additional / int(sizeof(float) * 4);
    if (frames <= 0) return;
    std::vector<float> out(size_t(frames) * 4, 0.0f);
    std::lock_guard<std::mutex> lock(p->voicesLock_);
    const float glide = 1.0f - std::exp(-1.0f / (0.010f * 48000.0f));
    for (Voice& v : p->voices_) {
        const float left = 1.0f - std::max(v.side, 0.0f) * 0.7f, right = 1.0f - std::max(-v.side, 0.0f) * 0.7f;
        const float step = v.hz / 48000.0f;
        for (int f = 0; f < frames; ++f) {
            v.now += (v.level - v.now) * glide;
            if (v.now < 1e-5f && v.level == 0.0f) continue;
            v.phase += step;
            v.phase -= std::floor(v.phase);
            const float s = std::sin(v.phase * 6.2831853f) * v.now;
            out[size_t(f) * 4 + 2] += s * left;
            out[size_t(f) * 4 + 3] += s * right;
        }
    }
    for (int f = 0; f < frames; ++f)
        for (int c = 2; c < 4; ++c) out[size_t(f) * 4 + size_t(c)] = std::clamp(out[size_t(f) * 4 + size_t(c)], -1.0f, 1.0f);
    SDL_PutAudioStreamData(stream, out.data(), int(out.size() * sizeof(float)));
}

void PadLink::stop() {
    if (pad_) {
        SDL_RumbleGamepad(pad_, 0, 0, 0);
        SDL_RumbleGamepadTriggers(pad_, 0, 0, 0);
        if (lastTriggers_ > 0 && SDL_GetGamepadType(pad_) == SDL_GAMEPAD_TYPE_PS5) {
            DualSenseEffects e{};
            e.enableBits1 = 0x04 | 0x08; // (the right and left triggers' effects)
            triggerEffect(e.rightTrigger, 0);
            triggerEffect(e.leftTrigger, 0);
            SDL_SendGamepadEffect(pad_, &e, sizeof(e));
        }
    }
    lastTriggers_ = -1;
    std::memset(lastRumble_, 0, sizeof(lastRumble_));
    {
        std::lock_guard<std::mutex> lock(voicesLock_);
        for (Voice& v : voices_) v.level = 0.0f;
    }
    std::fill(std::begin(shown), std::end(shown), 0.0f);
}


// ---------------------------------------------------------------- the layout

const char* PadLink::actionName(int a) { return a >= 0 && a < Actions ? ActionNames[a] : "?"; }
const char* PadLink::actionKey(int a) { return a >= 0 && a < Actions ? ActionKeys[a] : "?"; }
const char* PadLink::analogName(int a) { return a >= 0 && a < Analogs ? AnalogNames[a] : "?"; }
const char* PadLink::analogKey(int a) { return a >= 0 && a < Analogs ? AnalogKeys[a] : "?"; }
const char* PadLink::ffbName(int c) { return c >= 0 && c < SWE1R_FFB_CATEGORIES ? FfbNames[c] : "?"; }
const char* PadLink::ffbKey(int c) { return c >= 0 && c < SWE1R_FFB_CATEGORIES ? FfbKeys[c] : "?"; }

std::string PadLink::axisName(int axis) {
    switch (axis) {
    case SDL_GAMEPAD_AXIS_LEFTX: return "Left stick X";
    case SDL_GAMEPAD_AXIS_LEFTY: return "Left stick Y";
    case SDL_GAMEPAD_AXIS_RIGHTX: return "Right stick X";
    case SDL_GAMEPAD_AXIS_RIGHTY: return "Right stick Y";
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return "LT / L2";
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return "RT / R2";
    default: return "none";
    }
}

std::string PadLink::inputName(Input in) {
    if (in.kind == Input::Button) {
        switch (in.code) {
        case SDL_GAMEPAD_BUTTON_SOUTH: return "A / Cross";
        case SDL_GAMEPAD_BUTTON_EAST: return "B / Circle";
        case SDL_GAMEPAD_BUTTON_WEST: return "X / Square";
        case SDL_GAMEPAD_BUTTON_NORTH: return "Y / Triangle";
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return "LB / L1";
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return "RB / R1";
        case SDL_GAMEPAD_BUTTON_BACK: return "View / Create";
        case SDL_GAMEPAD_BUTTON_START: return "Menu / Options";
        case SDL_GAMEPAD_BUTTON_GUIDE: return "Guide / PS";
        case SDL_GAMEPAD_BUTTON_LEFT_STICK: return "Left stick click";
        case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return "Right stick click";
        case SDL_GAMEPAD_BUTTON_DPAD_UP: return "D-pad up";
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return "D-pad down";
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return "D-pad left";
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return "D-pad right";
        case SDL_GAMEPAD_BUTTON_TOUCHPAD: return "Touchpad";
        default: {
            const char* s = SDL_GetGamepadStringForButton(SDL_GamepadButton(in.code));
            return s ? s : "?";
        }
        }
    }
    if (in.kind == Input::AxisPlus || in.kind == Input::AxisMinus) {
        const bool trigger = in.code == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || in.code == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
        if (trigger) return axisName(in.code);
        const bool x = in.code == SDL_GAMEPAD_AXIS_LEFTX || in.code == SDL_GAMEPAD_AXIS_RIGHTX;
        const bool plus = in.kind == Input::AxisPlus;
        const char* stick = (in.code == SDL_GAMEPAD_AXIS_LEFTX || in.code == SDL_GAMEPAD_AXIS_LEFTY) ? "Left stick " : "Right stick ";
        return std::string(stick) + (x ? (plus ? "right" : "left") : (plus ? "down" : "up"));
    }
    return "";
}

void PadLink::setDefaultLayout() {
    for (auto& action : bind)
        for (Input& in : action) in = Input();
    auto button = [](SDL_GamepadButton b) { return Input{Input::Button, uint8_t(b)}; };
    bind[SWE1R_ACTION_BOOST][0] = button(SDL_GAMEPAD_BUTTON_SOUTH);
    bind[SWE1R_ACTION_SLIDE][0] = button(SDL_GAMEPAD_BUTTON_EAST);
    bind[SWE1R_ACTION_SLIDE][1] = button(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
    bind[SWE1R_ACTION_REPAIR][0] = button(SDL_GAMEPAD_BUTTON_WEST);
    bind[SWE1R_ACTION_CAMERA][0] = button(SDL_GAMEPAD_BUTTON_NORTH);
    bind[SWE1R_ACTION_CAMERA][1] = button(SDL_GAMEPAD_BUTTON_DPAD_UP);
    bind[SWE1R_ACTION_LOOK_BACK][0] = button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
    bind[SWE1R_ACTION_LOOK_BACK][1] = button(SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    bind[SWE1R_ACTION_LOOK_BACK][2] = button(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
    bind[SWE1R_ACTION_ROLL_LEFT][0] = button(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
    bind[SWE1R_ACTION_ROLL_RIGHT][0] = button(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
    bind[SWE1R_ACTION_SPECIAL][0] = button(SDL_GAMEPAD_BUTTON_BACK);
    bind[SWE1R_ACTION_MENU][0] = button(SDL_GAMEPAD_BUTTON_START);
    bind[Headlight][0] = button(SDL_GAMEPAD_BUTTON_LEFT_STICK);
    bind[Headlight][1] = button(SDL_GAMEPAD_BUTTON_TOUCHPAD);
    analog[Turn] = {SDL_GAMEPAD_AXIS_LEFTX, false, 1.0f};
    analog[Pitch] = {SDL_GAMEPAD_AXIS_LEFTY, false, 1.0f};
    analog[Roll] = {SDL_GAMEPAD_AXIS_RIGHTX, false, 1.0f};
    analog[Throttle] = {SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, false, 1.0f};
    analog[Brake] = {SDL_GAMEPAD_AXIS_LEFT_TRIGGER, false, 1.0f};
}

void PadLink::dropTakenInputs(int action) {
    for (Input& mine : bind[action])
        for (int a = 0; a < Actions; ++a)
            for (const Input& in : bind[a])
                if (a != action && in.kind != Input::None && in.kind == mine.kind && in.code == mine.code) mine = Input();
}

void PadLink::setDefaults() {
    enabled = true;
    setDefaultLayout();
    deadzone = 0.10f;
    steerCurve = 1.0f;
    compensateGameDeadzone = true;
    boostPulse = true;
    boostPulseStrength = 1.0f;
    ffbForceOn = true;
    for (float& g : ffbGain) g = 1.0f;
    ffbGain[SWE1R_FFB_AUTOCENTER] = 0.0f; // (see the header)
    rumbleStrength = 1.0f;
    triggerRumble = true;
    adaptiveTriggers = true;
    brakeFeel = 0.5f;
    hdHaptics = true;
    hapticStrength = 1.0f;
}

std::string PadLink::bindingsText(int action) const {
    std::string text;
    for (const Input& in : bind[action]) {
        const char* s = nullptr;
        std::string sign;
        if (in.kind == Input::Button) s = SDL_GetGamepadStringForButton(SDL_GamepadButton(in.code));
        else if (in.kind != Input::None) s = SDL_GetGamepadStringForAxis(SDL_GamepadAxis(in.code)), sign = in.kind == Input::AxisPlus ? "+" : "-";
        if (!s) continue;
        if (!text.empty()) text += ",";
        text += sign + s;
    }
    return text.empty() ? "none" : text;
}

void PadLink::setBindings(int action, const std::string& text) {
    if (action < 0 || action >= Actions || text.empty()) return;
    for (Input& in : bind[action]) in = Input();
    int slot = 0;
    for (size_t at = 0; at <= text.size() && slot < Slots;) {
        size_t end = text.find(',', at);
        if (end == std::string::npos) end = text.size();
        std::string part = text.substr(at, end - at);
        at = end + 1;
        if (part.empty() || part == "none") continue;
        if (part[0] == '+' || part[0] == '-') {
            const SDL_GamepadAxis a = SDL_GetGamepadAxisFromString(part.c_str() + 1);
            if (a != SDL_GAMEPAD_AXIS_INVALID) bind[action][slot++] = {part[0] == '+' ? Input::AxisPlus : Input::AxisMinus, uint8_t(a)};
        } else {
            const SDL_GamepadButton b = SDL_GetGamepadButtonFromString(part.c_str());
            if (b != SDL_GAMEPAD_BUTTON_INVALID) bind[action][slot++] = {Input::Button, uint8_t(b)};
        }
    }
}

std::string PadLink::analogText(int a) const {
    const char* s = analog[a].axis >= 0 ? SDL_GetGamepadStringForAxis(SDL_GamepadAxis(analog[a].axis)) : nullptr;
    return s ? std::string(analog[a].invert ? "-" : "") + s : "none";
}

void PadLink::setAnalog(int a, const std::string& text) {
    if (a < 0 || a >= Analogs || text.empty()) return;
    if (text == "none") {
        analog[a] = Analog();
        return;
    }
    const bool invert = text[0] == '-';
    const SDL_GamepadAxis axis = SDL_GetGamepadAxisFromString(text.c_str() + (invert ? 1 : 0));
    if (axis != SDL_GAMEPAD_AXIS_INVALID) analog[a].axis = int(axis), analog[a].invert = invert;
}

float PadLink::axisValue(int axis) const {
    if (!pad_ || axis < 0) return 0.0f;
    return std::clamp(float(SDL_GetGamepadAxis(pad_, SDL_GamepadAxis(axis))) / 32767.0f, -1.0f, 1.0f);
}

bool PadLink::held(Input in) const {
    if (!pad_) return false;
    if (in.kind == Input::Button) return SDL_GetGamepadButton(pad_, SDL_GamepadButton(in.code));
    if (in.kind == Input::AxisPlus) return axisValue(in.code) > 0.5f;
    if (in.kind == Input::AxisMinus) return axisValue(in.code) < -0.5f;
    return false;
}

void PadLink::listen(int action, int slot) {
    stopListening();
    listenAction_ = action, listenSlot_ = slot;
    for (int b = 0; b < 32; ++b) listenButtons_[b] = pad_ && SDL_GetGamepadButton(pad_, SDL_GamepadButton(b));
    for (int a = 0; a < 8; ++a) listenAxes_[a] = axisValue(a);
}

void PadLink::listenAnalog(int a) {
    listen(-1, 0);
    listenAnalog_ = a;
}

void PadLink::stopListening() { listenAction_ = -1, listenAnalog_ = -1; }

void PadLink::hear() {
    if (!pad_ || (listenAction_ < 0 && listenAnalog_ < 0)) return;
    // A button newly down, or an axis pushed far from where it was.
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && b < 32; ++b) {
        const bool down = SDL_GetGamepadButton(pad_, SDL_GamepadButton(b));
        if (down && !listenButtons_[b] && listenAction_ >= 0) {
            bind[listenAction_][listenSlot_] = {Input::Button, uint8_t(b)};
            stopListening();
            return;
        }
        listenButtons_[b] = listenButtons_[b] && down;
    }
    for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT && a < 8; ++a) {
        const float v = axisValue(a);
        if (std::fabs(v - listenAxes_[a]) < 0.6f) continue;
        if (listenAction_ >= 0) bind[listenAction_][listenSlot_] = {v >= 0.0f ? Input::AxisPlus : Input::AxisMinus, uint8_t(a)};
        else {
            const bool trigger = a == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || a == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
            // (the way it was pushed is the control's positive way: right, down, more throttle or brake)
            analog[listenAnalog_].axis = a;
            analog[listenAnalog_].invert = !trigger && v < 0.0f;
        }
        stopListening();
        return;
    }
}

void PadLink::update(Swe1rPicture* block, SDL_Gamepad* pad, bool held) {
    if (pad != pad_) {
        stop();
        pad_ = pad;
    }
    if (!block) return;
    if (!enabled || !pad) {
        block->padConnected = 0;
        block->padButtons = 0;
        if (pad) stop();
        return;
    }
    hear();
    // The force feedback's categories at their strengths (the DLL applies them to each effect).
    for (int c = 0; c < SWE1R_FFB_CATEGORIES; ++c) block->ffbGains[c] = uint16_t(std::lround(std::clamp(ffbGain[c], 0.0f, 2.0f) * 10000.0f));
    const bool driving = block->padDriving != 0;
    const bool listening = listenAction_ >= 0 || listenAnalog_ >= 0;
    boostState = block->boostState;
    const bool dualSense = SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_PS5;
    const uint64_t ms = SDL_GetTicks();
    // The triggers the throttle and the brake are on (0 left, 1 right; -1 not a trigger).
    auto triggerSide = [](int axis) { return axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? 0 : axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER ? 1 : -1; };
    const int throttleSide = triggerSide(analog[Throttle].axis), brakeSide = triggerSide(analog[Brake].axis);
    // The boost's kick on the throttle's trigger, when it becomes ready (a throttle on a trigger only).
    if (boostState == 2 && lastBoost_ != 2 && driving && boostPulse && boostPulseStrength > 0.0f && throttleSide >= 0 && !held)
        pulseFromMs_ = ms ? ms : 1;
    lastBoost_ = boostState;
    if (pulseFromMs_ && ms - pulseFromMs_ >= 240) pulseFromMs_ = 0;
    const bool pulse = pulseFromMs_ && pulseOn(ms - pulseFromMs_);
    // The game's actions from the layout (at rest while EP1ReTraced has the controller, or waits for an input).
    uint32_t actions = 0;
    float axes[Analogs] = {0, 0, 0, 0, 0};
    if (!held && !listening) {
        for (int a = 0; a < SWE1R_ACTIONS; ++a)
            for (const Input& in : bind[a])
                if (this->held(in)) actions |= 1u << a;
        for (int a = 0; a < Analogs; ++a) {
            if (analog[a].axis < 0) continue;
            float v = axisValue(analog[a].axis);
            if (analog[a].invert) v = -v;
            const bool trigger = a == Throttle || a == Brake;
            if (trigger) v = std::max(v, 0.0f);
            // Past its deadzone, then the response, then the game's own deadzone (15%) skipped.
            const float dz = trigger ? deadzone * 0.5f : deadzone;
            if (a == Brake && std::fabs(v) > dz + 0.25f) actions |= 1u << SWE1R_ACTION_BRAKE; // (the game's brake: its button)
            float m = std::max(0.0f, (std::fabs(v) - dz) / std::max(1.0f - dz, 1e-3f));
            m = std::min(m * std::clamp(analog[a].sensitivity, 0.25f, 4.0f), 1.0f);
            if (a == Turn) m = std::pow(m, std::max(steerCurve, 0.1f));
            if (compensateGameDeadzone && m > 0.0f) m = 0.15f + 0.85f * m;
            axes[a] = std::copysign(std::min(m, 1.0f), v);
        }
    }
    // EP1ReTraced's own: the headlight, at each press while driving.
    bool headlight = false;
    for (const Input& in : bind[Headlight]) headlight |= this->held(in);
    if (headlight && !headlightHeld_ && driving && !held && !listening) ++headlightPresses;
    headlightHeld_ = headlight;
    const bool menus = !driving && !held && !listening;
    if (menus) {
        // The menus (the front end, the pause menu, the results, cutscenes), as a keyboard: A Enter (the game's
        // confirm), B and Start Escape (its back), the D-pad the arrow keys (the left stick's own kept). A
        // button already held when the menus came (A boosting over the finish line, the D-pad rolling as the
        // pause menu opens) counts only once let go and pressed again.
        const SDL_GamepadButton buttons[6] = {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_DPAD_UP,
                                              SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT};
        const uint32_t keys[6] = {SWE1R_PAD_ENTER, 1u << SWE1R_ACTION_MENU, SWE1R_PAD_UP, SWE1R_PAD_DOWN, SWE1R_PAD_LEFT, SWE1R_PAD_RIGHT};
        actions &= 1u << SWE1R_ACTION_MENU;
        for (int i = 0; i < 6; ++i) {
            const bool down = SDL_GetGamepadButton(pad, buttons[i]);
            if (!inMenus_ && down) heldIntoMenus_ |= 1u << i;
            if (!down) heldIntoMenus_ &= ~(1u << i);
            if (down && !(heldIntoMenus_ & (1u << i))) actions |= keys[i];
        }
        axes[Roll] = axes[Throttle] = axes[Brake] = 0.0f;
    }
    inMenus_ = menus;
    auto toShort = [](float v) { return int16_t(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f)); };
    block->padAxes[0] = toShort(axes[Turn]);
    block->padAxes[1] = toShort(axes[Pitch]);
    block->padAxes[2] = toShort(axes[Roll]);
    block->padAxes[3] = 0;
    block->padAxes[4] = 0; // (the brake is its button)
    block->padAxes[5] = toShort(axes[Throttle]);
    block->padButtons = actions;
    block->padConnected = 1;

    // The game's force feedback (the DLL works it out every game frame), played on it at the rumble's
    // strength: sent when it changes, and again now and then (each lasts 200 ms: an EP1ReTraced that stops leaves no
    // motor running). The boost's kick on the throttle's trigger at its own strength.
    const float k = std::clamp(rumbleStrength, 0.0f, 2.0f);
    auto scaled = [&](uint16_t v) { return uint16_t(std::lround(std::clamp(float(v) * k, 0.0f, 65535.0f))); };
    if (hdHaptics && dualSense) openHaptics();
    else if (haptics_) closeHaptics();
    uint16_t sent[4] = {scaled(block->rumble[0]), scaled(block->rumble[1]), scaled(block->rumble[2]), scaled(block->rumble[3])};
    if (!triggerRumble) sent[2] = sent[3] = 0;
    if (haptics_) {
        // The haptics' voices (the DLL's, at their strength).
        std::lock_guard<std::mutex> lock(voicesLock_);
        const float hk = std::clamp(hapticStrength, 0.0f, 2.0f);
        for (int i = 0; i < 4; ++i) {
            Voice& v = voices_[i];
            const float hz = float(block->voices[i].hz);
            if (hz > 0.0f) v.hz = hz;
            v.level = hz > 0.0f ? std::clamp(float(block->voices[i].level) / 65535.0f * hk, 0.0f, 1.0f) : 0.0f;
            v.side = float(block->voices[i].side) / 32767.0f;
        }
        for (uint16_t& r : sent) r = 0; // (no rumble besides: its haptics play it)
    }
    if (pulse && !dualSense) // (the Xbox trigger's motor; the DualSense's trigger vibrates: below)
        sent[2 + throttleSide] = uint16_t(std::lround(std::clamp(boostPulseStrength * 0.5f, 0.0f, 1.0f) * 65535.0f));
    if (std::memcmp(sent, lastRumble_, sizeof(sent)) != 0 || ms - lastRumbleMs_ > 100) {
        SDL_RumbleGamepad(pad, sent[0], sent[1], 200);
        if (sent[2] || sent[3] || lastRumble_[2] || lastRumble_[3]) SDL_RumbleGamepadTriggers(pad, sent[2], sent[3], 200);
        std::memcpy(lastRumble_, sent, sizeof(sent));
        lastRumbleMs_ = ms;
    }
    // The DualSense's triggers: resistance as the game's conditions are strong (the left, the right); the
    // brake's trigger, while driving, stiff from where the brake bites (where its button is pressed: a pedal's
    // feel), unless the game's resistance is the stronger; on the throttle's trigger, the boost's kick (a
    // vibration) while it plays.
    int resistance[2] = {0, 0}, start[2] = {0, 0};
    if (adaptiveTriggers && dualSense) {
        for (int i = 0; i < 2; ++i)
            resistance[i] = int(std::lround(std::clamp(float(block->triggerResistance[i]) / 65535.0f * k, 0.0f, 1.0f) * 200.0f)) / 8 * 8;
        const int pedal = int(std::lround(std::clamp(brakeFeel, 0.0f, 1.0f) * 200.0f)) / 8 * 8;
        if (brakeSide >= 0 && driving && !held && pedal > resistance[brakeSide]) {
            resistance[brakeSide] = pedal;
            start[brakeSide] = int(std::lround(std::clamp(deadzone * 0.5f + 0.25f, 0.0f, 0.9f) * 255.0f)); // (see the brake above)
        }
    }
    const bool kick = pulse && dualSense;
    const int64_t state = int64_t(resistance[0]) | int64_t(resistance[1]) << 8 | int64_t(start[0]) << 16 | int64_t(start[1]) << 24 |
                          (kick ? (int64_t(1) << 32 | int64_t(throttleSide) << 33) : 0);
    if (dualSense && state != lastTriggers_) {
        DualSenseEffects e{};
        e.enableBits1 = 0x04 | 0x08; // (the right and left triggers' effects)
        triggerEffect(e.rightTrigger, resistance[1], start[1]);
        triggerEffect(e.leftTrigger, resistance[0], start[0]);
        if (kick)
            vibrationEffect(throttleSide == 1 ? e.rightTrigger : e.leftTrigger,
                            std::max(1, int(std::lround(std::clamp(boostPulseStrength, 0.0f, 2.0f) * 4.0f))), 60);
        SDL_SendGamepadEffect(pad, &e, sizeof(e));
        lastTriggers_ = state;
    }
    for (int i = 0; i < 4; ++i) shown[i] = std::clamp(float(sent[i]) / 65535.0f, 0.0f, 1.0f);
    shown[4] = float(std::max(resistance[0], resistance[1])) / 200.0f;
}
