#pragma once

// Inside the game: the controller (SDL gamepad: Xbox, DualSense...) turned into the game's actions by
// EP1ReTraced's own layout (the Controller tab: any button or stick for any action), given to the game as its
// "EP1ReTraced Gamepad" (the DLL's virtual joystick, ddraw/src/vpad.cpp, whose mapping in the game is
// fixed) through the picture block; and the game's force feedback played back on it, each category at the
// strength the menu gives it: rumble (both motors), the Xbox triggers' motors, the DualSense's adaptive
// triggers (resistance; a kick on the throttle's trigger when the boost is ready) and its HD haptics.

#include "swe1r_picture.h"

#include <mutex>
#include <string>

struct SDL_Gamepad;
struct SDL_AudioStream;

class PadLink {
public:
    // An input of the controller: a button, or one half of an axis (a trigger: its plus half).
    struct Input {
        enum Kind : uint8_t { None, Button, AxisPlus, AxisMinus };
        Kind kind = None;
        uint8_t code = 0; // an SDL_GamepadButton or SDL_GamepadAxis
    };
    static constexpr int Slots = 3; // inputs per action
    // The game's actions, then EP1ReTraced's own (never given to the game): the headlights on or off.
    enum { Headlight = SWE1R_ACTIONS, Actions };
    // The analog controls, each on an axis.
    enum { Turn, Pitch, Roll, Throttle, Brake, Analogs };
    struct Analog {
        int axis = -1; // an SDL_GamepadAxis, -1 = none
        bool invert = false;
        float sensitivity = 1.0f; // its travel times this (full sooner above 1)
    };

    // The settings (the menu's, kept in the settings file).
    bool enabled = true;          // the game reads the controller through EP1ReTraced (the DLL: from the next start)
    Input bind[Actions][Slots];
    Analog analog[Analogs];
    float deadzone = 0.10f;       // the sticks' (the triggers': half of it)
    float steerCurve = 1.0f;      // the turn's response: the stick's travel to this power
    bool compensateGameDeadzone = true; // the game's own (15% of each axis) left out: the stick's first move turns
    bool boostPulse = true;       // a kick on the throttle's trigger when the boost becomes ready (DualSense, Xbox)
    float boostPulseStrength = 1.0f; // 0..2
    bool ffbForceOn = true;       // the game's force feedback on, every category at full (the DLL: from the next start)
    // Each category's strength (0..2). Auto-centring off: the game's always-on spring that holds a joystick in
    // the middle (a pad's sticks centre themselves), as the triggers' resistance a stiff throttle all race.
    float ffbGain[SWE1R_FFB_CATEGORIES] = {1, 1, 1, 1, 1, 1, 0, 1};
    float rumbleStrength = 1.0f;  // 0..2
    bool triggerRumble = true;    // the Xbox triggers' motors
    bool adaptiveTriggers = true; // the DualSense's trigger resistance
    float brakeFeel = 0.5f;       // DualSense: the brake's trigger stiffens where the brake bites (0 off .. 1)
    bool hdHaptics = true;        // the DualSense's actuators played as sound (on USB: its own audio device)
    float hapticStrength = 1.0f;  // 0..2

    PadLink() { setDefaults(); }
    PadLink(const PadLink&) = delete;
    PadLink& operator=(const PadLink&) = delete;
    ~PadLink();
    // Every setting as it comes (the layout included).
    void setDefaults();
    void setDefaultLayout();
    // An action the settings file does not know yet (added since): its default inputs, but those another has.
    void dropTakenInputs(int action);

    // Once a frame. held: EP1ReTraced has the controller (its menu, photo mode, free fly): the game sees it at
    // rest (and feels nothing new). While the game's racer drives (the DLL says: block->padDriving) the
    // layout; else the menus', as a keyboard (A Enter, B and Start Escape, the D-pad the arrow keys; the
    // left stick moves about too).
    void update(Swe1rPicture* block, SDL_Gamepad* pad, bool held);
    void stop();
    uint32_t headlightPresses = 0; // the headlight's input pressed while driving, a count so far
    // At EP1ReTraced's exit, before SDL goes: the motors stopped, the haptics' sound closed, the game told there is
    // no controller now.
    void shutdown(Swe1rPicture* block);
    // What it played last (for the menu): heavy, light, left trigger, right trigger, resistance (0..1).
    float shown[5] = {0, 0, 0, 0, 0};
    // The haptics' state, for the menu: playing (on its audio device), or why not.
    std::string hapticsState() const;
    uint32_t boostState = 0; // the game's, last read (0 not ready, 1 charging, 2 ready)

    // Names, for the menu and the settings file.
    static const char* actionName(int action);
    static const char* actionKey(int action); // (the settings file's)
    static const char* analogName(int a);
    static const char* analogKey(int a);
    static const char* ffbName(int category);
    static const char* ffbKey(int category);
    static std::string inputName(Input in);
    static std::string axisName(int axis);
    std::string bindingsText(int action) const;   // e.g. "a,rightshoulder,+lefttrigger"
    void setBindings(int action, const std::string& text);
    std::string analogText(int a) const;          // e.g. "leftx" or "-lefty"
    void setAnalog(int a, const std::string& text);

    // The menu waiting for an input to give an action's slot (or an analog control): the next button
    // pressed or axis pushed far (from how they were when it started).
    void listen(int action, int slot);
    void listenAnalog(int a);
    void stopListening();
    int listeningAction() const { return listenAction_; }
    int listeningSlot() const { return listenSlot_; }
    int listeningAnalog() const { return listenAnalog_; }

private:
    void openHaptics();
    void closeHaptics();
    static void fillHaptics(void* self, SDL_AudioStream* stream, int additional, int total);
    float axisValue(int axis) const; // -1..1 (a trigger 0..1)
    bool held(Input in) const;
    void hear(); // the listening

    SDL_AudioStream* haptics_ = nullptr;
    uint64_t hapticsTriedMs_ = 0;
    bool noHapticsDevice_ = false;
    std::mutex voicesLock_;
    struct Voice {
        float hz = 0.0f, level = 0.0f, side = 0.0f; // what the DLL says (level 0..1)
        float now = 0.0f, phase = 0.0f;             // the sound's level gliding to it, its phase
    } voices_[4];
    SDL_Gamepad* pad_ = nullptr;
    uint64_t lastRumbleMs_ = 0;
    uint16_t lastRumble_[4] = {0, 0, 0, 0};
    int64_t lastTriggers_ = -1;   // the DualSense triggers' effects last sent (as one number)
    uint32_t lastBoost_ = 0;      // the boost's state last seen (its kick when it becomes ready)
    bool headlightHeld_ = false;  // its input held last frame
    bool inMenus_ = false;        // the menus' mapping last frame
    uint32_t heldIntoMenus_ = 0;  // the menus' buttons held when they came (each counts once let go)
    uint64_t pulseFromMs_ = 0;    // when the kick started (0: none)
    int listenAction_ = -1, listenSlot_ = 0, listenAnalog_ = -1;
    bool listenButtons_[32] = {};
    float listenAxes_[8] = {};
};
