#include "gpu.h"
#include "safe_write.h"
#include "system_info.h"
#include "version.h"
#include "swe1r_picture_link.h"
#include "client_settings.h"
#include "pad_fly.h"
#include "level_lights.h"
#include "pad_link.h"
#include "win_util.h"
#include "png_text.h"
#include "movie.h"
#include "recorder.h"
#include "host_window.h"
#include "renderer.h"
#include "speed.h"
#include "swe1r.h"
#include "swe1r_link.h"
#include "swe1r_replay.h"
#include "swe1r_look.h"
#include "control.h"
#include "ui.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_internal.h> // (ImGuiItemFlags_MixedValue: a box partly ticked)

#include <algorithm>
#include <iterator>
#include <atomic>
#include <array>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>

namespace {

struct Vec3 {
    float x, y, z;
};
Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
float length(Vec3 v) { return std::sqrt(dot(v, v)); }
Vec3 normalize(Vec3 v) { return v * (1.0f / length(v)); }
void store(float out[4], Vec3 v, float w = 0.0f) {
    out[0] = v.x;
    out[1] = v.y;
    out[2] = v.z;
    out[3] = w;
}

constexpr float DegToRad = 3.14159265f / 180.0f;
// With the denoiser off, frames are averaged until the view changes. While only
// animation changes (clouds, day cycle) the average keeps a rolling window
// of about this many frames instead of restarting every frame.
constexpr float AnimatedAccumulationFrames = 16.0f;

// Rotation about the vertical axis; (1, 0, 0) turns towards (cos a, 0, sin a).
Vec3 rotateY(Vec3 v, float angle) {
    float c = std::cos(angle), s = std::sin(angle);
    return {v.x * c - v.z * s, v.y, v.x * s + v.z * c};
}

// Rotates v by the unit quaternion q (x, y, z, w).
Vec3 rotate(const float q[4], Vec3 v) {
    Vec3 u{q[0], q[1], q[2]};
    Vec3 t = cross(u, v) * 2.0f;
    return v + t * q[3] + cross(u, t);
}

// Perspective camera for the free-fly and game views: an eye, a yaw (0 = +x, increasing
// turns right), a pitch (positive looks up) and a vertical
// field of view.
struct PerspectiveCamera {
    Vec3 eye{128.0f, 60.0f, 128.0f};
    float yaw = 0.0f, pitch = -0.4f, fovDeg = 60.0f;
    // Set by someone else's camera (the game's, which can roll): forward and up instead of
    // yaw and pitch.
    bool fixedBasis = false;
    Vec3 fixedForward{1.0f, 0.0f, 0.0f}, fixedUp{0.0f, 1.0f, 0.0f};

    Vec3 forward() const {
        if (fixedBasis) return fixedForward;
        return {std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw)};
    }
    Vec3 right() const { return normalize(cross(forward(), fixedBasis ? fixedUp : Vec3{0.0f, 1.0f, 0.0f})); }
    Vec3 up() const { return cross(right(), forward()); }
    // Turned by the user (mouse, pad): from yaw and pitch again, where it looks now (a roll dropped).
    void unroll() {
        if (fixedBasis) lookAt(eye, eye + fixedForward);
    }
    void lookAt(Vec3 from, Vec3 to) {
        fixedBasis = false;
        eye = from;
        Vec3 d = normalize(to - from);
        yaw = std::atan2(d.z, d.x);
        pitch = std::asin(std::clamp(d.y, -1.0f, 1.0f));
    }
    // Perspective constants (see FrameConstants in common.slang).
    void fill(FrameConstants& fc, float aspect) const {
        float t = std::tan(0.5f * fovDeg * DegToRad);
        store(fc.camPos, eye);
        store(fc.camRight, right() * (t * aspect));
        store(fc.camUp, up() * t);
        store(fc.camForward, forward());
    }
    void ray(float ndcX, float ndcY, float aspect, float origin[3], float dir[3]) const {
        float t = std::tan(0.5f * fovDeg * DegToRad);
        Vec3 d = normalize(forward() + right() * (ndcX * t * aspect) + up() * (ndcY * t));
        origin[0] = eye.x, origin[1] = eye.y, origin[2] = eye.z;
        dir[0] = d.x, dir[1] = d.y, dir[2] = d.z;
    }
};

// Sun direction for a time of day (hours): latitude 40 N, declination +10 deg.
// World x = east, z = north, y = up.
Vec3 sunDirection(float hours) {
    const float latitude = 40.0f * DegToRad, declination = 10.0f * DegToRad;
    float hourAngle = (hours - 12.0f) / 24.0f * 2.0f * 3.14159265f;
    return normalize({-std::cos(declination) * std::sin(hourAngle),
                      std::sin(declination) * std::sin(latitude) +
                          std::cos(declination) * std::cos(latitude) * std::cos(hourAngle),
                      std::sin(declination) * std::cos(latitude) -
                          std::cos(declination) * std::sin(latitude) * std::cos(hourAngle)});
}

// Irradiance above the atmosphere (scene units: sunlit surfaces land around paper white).
constexpr Vec3 SolarIrradiance{10.5f, 9.8f, 9.0f};
constexpr Vec3 MoonIrradiance{0.035f, 0.042f, 0.055f};

// Partial eye adaptation: brighten as daylight fades so night is lit by lamps and moon,
// not black. 1 in full daylight, up to 8x at night.
float adaptedExposure(float sunHeight) {
    // Sunlight through the atmosphere fades fast near the horizon, so ramp from just
    // above it (golden hour gets brighter, dusk does not drop to black).
    float t = std::clamp(sunHeight / 0.35f, 0.0f, 1.0f);
    float daylight = 10.0f * std::pow(t * t * (3.0f - 2.0f * t), 1.5f);
    return std::clamp(std::sqrt(10.12f / (daylight + 0.12f)), 1.0f, 8.0f);
}

// HDR state of the display the window is on, as reported by the OS through SDL.
struct DisplayHdr {
    bool enabled = false;
    float paperWhiteNits = 200.0f;
    float peakNits = 1000.0f;
};

DisplayHdr queryDisplayHdr(SDL_Window* window) {
    SDL_PropertiesID props = SDL_GetWindowProperties(window);
    DisplayHdr hdr;
    hdr.enabled = SDL_GetBooleanProperty(props, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false);
    // SDR white level is a multiple of 80 nits (scRGB 1.0); headroom is peak / SDR white.
    float sdrWhite = SDL_GetFloatProperty(props, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 2.5f);
    float headroom = SDL_GetFloatProperty(props, SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 5.0f);
    hdr.paperWhiteNits = std::max(sdrWhite, 1.0f) * 80.0f;
    hdr.peakNits = hdr.paperWhiteNits * std::max(headroom, 1.0f);
    return hdr;
}

const char* outputName(bool hdr) { return hdr ? "HDR10 (PQ, Rec.2020)" : "SDR (sRGB)"; }

} // namespace

// A Windows virtual key (from the game's window) as ImGui's key, for EP1ReTraced's menu inside the game.
ImGuiKey imguiKeyOfVirtualKey(uint32_t vk) {
    if (vk >= 'A' && vk <= 'Z') return ImGuiKey(ImGuiKey_A + int(vk - 'A'));
    if (vk >= '0' && vk <= '9') return ImGuiKey(ImGuiKey_0 + int(vk - '0'));
    switch (vk) {
    case 0x08: return ImGuiKey_Backspace;
    case 0x09: return ImGuiKey_Tab;
    case 0x0D: return ImGuiKey_Enter;
    case 0x10: return ImGuiMod_Shift;
    case 0x11: return ImGuiMod_Ctrl;
    case 0x12: return ImGuiMod_Alt;
    case 0x1B: return ImGuiKey_Escape;
    case 0x20: return ImGuiKey_Space;
    case 0x21: return ImGuiKey_PageUp;
    case 0x22: return ImGuiKey_PageDown;
    case 0x23: return ImGuiKey_End;
    case 0x24: return ImGuiKey_Home;
    case 0x25: return ImGuiKey_LeftArrow;
    case 0x26: return ImGuiKey_UpArrow;
    case 0x27: return ImGuiKey_RightArrow;
    case 0x28: return ImGuiKey_DownArrow;
    case 0x2E: return ImGuiKey_Delete;
    default: return ImGuiKey_None;
    }
}

int main(int argc, char** argv) {
    // --from-picture P: what EP1ReTraced wrote into one of its pictures (Renderer::saveScreenshot: EP1ReTraced
    // repro, look, settings) to find its view again: its options before the others given (theirs
    // win), its settings section from a copy in the temp folder (the user's file untouched), its look
    // applied over the track's when that track loads.
    std::vector<std::string> pictureArgs;
    std::vector<char*> pictureArgv;
    swe1r::LookFile::Section pictureLook;
    int pictureLookModel = -1;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--from-picture") != 0) continue;
        const std::string picture = argv[i + 1];
        std::string repro, settings, settingsSection;
        for (const auto& [key, text] : png_text::read(picture)) {
            if (key.ends_with(" repro")) repro = text;
            else if (key.ends_with(" settings")) settings = text;
            else if (key.ends_with(" look")) {
                size_t at = 0;
                while (at < text.size()) {
                    size_t end = text.find('\n', at);
                    if (end == std::string::npos) end = text.size();
                    const std::string line = text.substr(at, end - at);
                    const size_t eq = line.find('=');
                    if (eq != std::string::npos) pictureLook[line.substr(0, eq)] = line.substr(eq + 1);
                    at = end + 1;
                }
            }
        }
        if (repro.empty()) {
            std::fprintf(stderr, "--from-picture: %s has no view of EP1ReTraced's in it\n", picture.c_str());
            return 1;
        }
        pictureArgs.push_back(argv[0]);
        if (!settings.empty()) {
            // Its first line names the section it was taken with; that one becomes this run's.
            const size_t eol = settings.find('\n');
            if (settings.rfind("section: ", 0) == 0 && eol != std::string::npos) settingsSection = settings.substr(9, eol - 9);
            std::string body = eol != std::string::npos ? settings.substr(eol + 1) : settings;
            const std::filesystem::path copy = std::filesystem::temp_directory_path() / "EP1ReTraced" /
                                               (std::filesystem::path(picture).stem().string() + ".settings.ini");
            std::error_code ignored;
            std::filesystem::create_directories(copy.parent_path(), ignored);
            // (its section copied as both: the run reads the one of its kind)
            std::string out, inSection;
            size_t at = 0;
            std::string lines;
            while (at <= body.size()) {
                size_t end = body.find('\n', at);
                if (end == std::string::npos) end = body.size();
                std::string line = body.substr(at, end - at);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty() && line[0] == '[') inSection = line.substr(1, line.find(']') - 1);
                else if (inSection == settingsSection && !line.empty() && line.rfind("control", 0) != 0 && line.rfind("dataSet", 0) != 0)
                    lines += line + "\n"; // (a picture may be someone else's: it does not open the control channel nor choose files)
                at = end + 1;
            }
            out = "[standalone]\n" + lines + "\n[in the game]\n" + lines;
            std::ofstream(copy, std::ios::trunc) << out;
            pictureArgs.push_back("--settings");
            pictureArgs.push_back(copy.string());
            std::printf("--from-picture: its settings [%s] in %s\n", settingsSection.c_str(), copy.string().c_str());
        }
        // Only the view's own options, with numbers: a picture may be someone else's.
        const std::map<std::string, int> viewOptions = {{"--swe1r", 1}, {"--swe1r-pod", 1}, {"--eye", 3}, {"--look", 3},
                                                        {"--up", 3},    {"--fov", 1},       {"--time", 1}, {"--size", 1}};
        std::vector<std::string> words;
        for (size_t at = 0; at < repro.size();) {
            const size_t end = std::min(repro.find(' ', at), repro.size());
            if (end > at) words.push_back(repro.substr(at, end - at));
            at = end + 1;
        }
        for (size_t w = 0; w < words.size();) {
            const auto option = viewOptions.find(words[w]);
            const size_t values = option == viewOptions.end() ? 0 : size_t(option->second);
            bool good = values > 0 && w + values < words.size();
            for (size_t v = 1; good && v <= values; ++v) good = words[w + v].find_first_not_of("0123456789.+-ex") == std::string::npos;
            if (!good) {
                std::printf("--from-picture: \"%s\" ignored\n", words[w++].c_str());
                continue;
            }
            pictureArgs.insert(pictureArgs.end(), words.begin() + ptrdiff_t(w), words.begin() + ptrdiff_t(w + values + 1));
            w += values + 1;
        }
        for (int k = 1; k < argc; ++k)
            if (k != i && k != i + 1) pictureArgs.push_back(argv[k]);
        for (std::string& a : pictureArgs) pictureArgv.push_back(a.data());
        pictureArgv.push_back(nullptr);
        argc = int(pictureArgv.size()) - 1;
        argv = pictureArgv.data();
        std::printf("--from-picture: %s\n", repro.c_str());
        break;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0); // keep logs/validation output visible when piped
    std::printf("EP1ReTraced %s\n", tracerVersion());

    bool forceHdr = false, forceSdr = false, startDenoised = true;
    float quitAfterSeconds = 0.0f;
    const char* screenshotPath = nullptr; // saved after --quit-after seconds, just before exiting
    int windowWidth = 1600, windowHeight = 900; // pixels
    uint32_t startBounces = 4;
    // Scalability (FrameConstants::quality): the relief (0 flat, 1 normal maps only, 2 parallax from
    // the camera, 3 parallax everywhere) and parallax's most steps.
    int startRelief = 2, startParallaxSteps = 16; // (parallax in bounced light: 20% of the path tracing, not seen)
    int startTextureFilter = 8;                     // 0 bilinear, 1 trilinear, 2 / 4 / 8 / 16 anisotropic (8x: sharp and calm)
    float startEye[3]{}, startLook[3]{};      // --eye / --look: the free camera's position and aim
    bool hasEye = false;
    float startUp[3]{0.0f, 1.0f, 0.0f}, startFov = 0.0f; // --up (its roll), --fov (0: as it is)
    bool hasUp = false;
    float exposure = 0.5f;
    // Eye adaptation: the exposure follows the scene (dark places brightened, up to adaptationMax).
    bool eyeAdaptation = true;
    // Height fog in the path tracer (the game has distance fog): its colour (sRGB), how far one
    // sees through it (95% hidden; game units), how thick it is (it thins by e every so many game
    // units up from the track's lowest point), the sun's light in it.
    bool fogOn = true;
    float fogColour[3] = {0.82f, 0.78f, 0.70f};
    float fogVisibility = 5000.0f;
    float fogThickness = 300.0f;
    float fogSun = 8.0f;
    float fogGlow = 0.0f;    // the light the fog gives off itself, of its colour (a lava cave's haze; 1: a third of sunlit ground's)
    float vertexHue = 0.0f;  // how much the game's painted colours (the vertex colours' hue, not their shading) tint the textures
    float fogForward = 0.6f; // how much of the sunlight it scatters forwards (the glow and shafts towards the sun); the rest evenly
    float adaptationMax = 4.0f;
    float adaptation = 1.0f; // its current factor
    // The headlights: a spot on the nose of each of the pod's engines (without a pod, one at the camera), their power
    // (1 as bright as daylight, the falloff softened: pathtrace.slang), and how much they are on now. On as each race
    // starts, then by the player (F, the controller's button).
    float darkLamp = 1.0f;
    float lampOn = 0.0f;      // how much it is on now
    bool lampWanted = false;  // whether they should be on
    float lampExposure = 1.0f; // the eye adaptation their power goes with (as bright on the screen whatever that is)
    float shutIn = 0.0f;       // how much the camera is shut in (a cave: 1), eased: the fog's light from the sky goes with it
    float lampHeld = 0.0f;     // in a tunnel with them on: the eye adaptation it was entered with, which opens no further (0: not in one)
    struct Headlight { Vec3 at, dir; };
    bool headlightRace = false; // a race followed, with the player's pod known (its headlights: these, or none)
    std::vector<Headlight> podHeadlights; // where the pod's are this frame (scene space; none: no pod)
    float peakOverride = 0.0f, paperWhiteOverride = 0.0f; // nits; 0 = use what Windows reports
    Streamline::UpscaleMode startUpscale = Streamline::UpscaleMode::Performance;
    int startFrameGen = -1; // --fg / --no-fg, or saved; -1: on, where the card has it (not for tools)
    bool vsync = true; // --no-vsync
    bool startRayReconstruction = true; // DLSS-RR denoising when available
    float timeOfDay = 10.5f;  // hours
    bool dayCycle = false;
    bool startMenuOpen = false;
    bool showStats = false; // the stats in the top right corner (F; inside the game, the game's F)
    // --record: a recording from the start (--quit-after ends and saves it); --record-codec h264 |
    // h265 | av1, --record-444, --record-qp N: for this run, over the saved settings.
    bool startRecording = false;
    std::string recordCodecArg;
    bool record444Arg = false;
    int recordQpArg = -1;
    uint32_t recordAudioPid = 0; // --record-audio-pid N: on its own, that process's sound (a test of the capture)
    // Inside the game, how it keeps up with EP1ReTraced (Swe1rPicture::waitForPicture): 0 it never waits
    // (EP1ReTraced's newest picture, maybe older), 1 it waits for the picture of its frame before, 2 in
    // step: each frame shown over EP1ReTraced's picture of that very frame.
    int gamePace = 2;
    float cpuMs = 0.0f;     // a frame's CPU time (its work, smoothed), for the stats
    uint32_t pictureFrameMade = 0; // inside the game: the game frame (+ 1) the last picture was made from
    int startTexture = -1; // --swe1r-texture: picked in the Textures tab (with the menu open)
    std::string startTab;  // --menu-tab: the menu's tab shown first (once)
    std::string startMapTab; // --menu-tab Textures/<map>: the Textures tab's map tab too (Emissive, Surface...)
    // Heat haze behind the pods' engines (their exhaust): how much it bends what is behind, how
    // fast it ripples.
    float heatHaze = 1.0f;     // how strong (part of a track's look)
    bool heatHazeOn = true;    // at all (this computer's setting)
    float heatHazeAmount = 1.0f; // how much, times the look's (this computer's setting)
    // Motion blur per pixel (this computer's settings): the share of a frame's motion the track (and
    // the sky) and the podracers are blurred along, apart (the track's textures already stretch
    // with speed).
    // Motion blur as a camera's shutter: degrees of a frame at the recording's rate (fixed rate, while
    // recording) or 60 fps; the blur is the motion during that time, whatever EP1ReTraced's frame rate.
    constexpr float MotionBlurTrackDefault = 30.0f, MotionBlurPodDefault = 60.0f;
    float motionBlurTrack = MotionBlurTrackDefault, motionBlurPod = MotionBlurPodDefault;
    bool motionBlurOn = true; // off: no cost at all (the pass returns at once)
    float heatSpeed = 1.5f;
    bool useLooks = true; // --swe1r-no-looks: the tracks' saved looks not applied (the options' values kept)
    // --swe1r <model>: the Star Wars Episode I Racer track shown (read from the game's files),
    // seen from the free fly camera; Boonta Training Course from the start when none is given.
    int swe1rModel = -1;
    int viewModel = -1; // --swe1r-model <model>: one of the game's models alone (a character, a pod), at rest
    std::map<uint32_t, std::array<float, 12>> viewModelRest; // its mesh groups' rest placements
    std::string swe1rDir;                           // --swe1r-dir: the game's data/lev01 (else found)
    float meshTint = 0.0f;   // --swe1r-tint: how much the baked vertex colours tint the textures
    bool allLightStreaks = false; // --swe1r-all-streaks: light streaks on every track that lists them
    int swe1rPod = 0;             // --swe1r-pod N: the racer whose pod sits at the start (-1 = none)
    bool swe1rViewStart = false;  // --swe1r-view-start: the camera at the start instead of over the track
    // --swe1r-picture: no window; each frame goes into the game instead (the EP1ReTraced ddraw.dll draws
    // it under the game's own), at the game's size. --swe1r-picture-test: a changing plain colour
    // instead of the frame (the hand-over alone).
    bool pictureOut = false, pictureTest = false;
    bool hidden = false; // --hidden: no window to see (for tools: --control)
    // --swe1r-window <hex>: the game's window (the DLL gives it); EP1ReTraced may show the game's frames in a
    // window of its own inside it (tracerShows), for its frame generation.
    void* gameWindow = nullptr;
    bool tracerShows = true; // inside the game: EP1ReTraced shows the game's frames (from the next start)
    // Inside the game, from its next start (the DLL reads them: display.cpp): its resolution ("auto": the
    // monitor's up to 16:9; "game": its own; else WxH), its window (borderless, or a window of a size:
    // "auto" the resolution fitted), the monitor (a point of it, "x,y"; empty: the primary).
    std::string gameResolution = "auto", gameWindowSize = "auto", gameMonitor;
    bool gameWindowed = false;
    // --swe1r-replay <file.swcap>: a recording made in the game (Alt+L there) played again in
    // EP1ReTraced's own window, as EP1ReTraced follows the game inside it (no game needed). --replay-from <at>
    // starts there; --replay-shots <at>[,<at>...] saves a picture at each (held --replay-hold
    // frames first, into --replay-out, default <file>_shots) and quits after the last;
    // --replay-speed <n> plays n recorded frames per frame. <at>: a frame number or a tag's name
    // ("mark2", "race-start#2", "race:#1"), then "+N" / "-N" frames. Space pauses, Left / Right step a
    // frame, Shift+Left / Right 5 seconds, Home the start.
    std::string replayPath, replayFrom, replayShotList, replayOut;
    // With --swe1r-picture too: the DLL's player plays the recording (the game's HUD over this
    // picture, as in the game) and says which frame (Swe1rPicture::replayFrame); its own block.
    std::string pictureName;
    uint32_t gamePid = 0;
    uint8_t gameLuid[8] = {};
    bool gameLuidGiven = false;
    int replayHold = 64, replaySpeed = 1;
    bool replayMoving = false; // --replay-moving: each picture taken as the replay reaches it, not held there
    bool sizeGiven = false;
    // The running game (through the EP1ReTraced probe): its track and camera, followed while racing.
    swe1r::GameLink gameLink;
    bool followGame = true;
    bool noInput = false; // --no-input: the keyboard, the mouse and controllers ignored (automated runs: the smoke test)
    // --smoke-batch <folder> [--smoke-tracks 115,1,...]: the smoke test in one run. Each track in turn, each of its views
    // along the lap (MeshScene::lapViews), path traced (settled) then the classic picture: a picture of each
    // (<model>-<view>-pathtraced.png, -classic.png) and a line of its speed in smoke.txt; then it quits.
    std::string smokeDir;
    std::vector<int> smokeTracks;
    int controlPort = 0; // --control <port>: the development control channel (control.h)
    bool controlChannel = false; // the Debug tab's: the control channel open on its own (port 47801), saved
    std::vector<int> livePodModels; // the game's pods the loaded scene was made with (their pod models)
    bool podSmoke = true;           // the pods' exhaust smoke quads (header slots 69, 70)
    bool replaceGameWorld = true; // the game leaves its track and pods to us and draws the rest
    bool replacingGameWorld = false; // asked for this frame
    bool leftGameCamera = false;     // free fly because the game's race stopped (not chosen)
    // The game's other models (effects, debris, objects): their mesh groups EP1ReTraced draws where
    // the game does, with how many copies each (the most the game drew at once), and when that
    // last grew (the scene is made again a moment later, not on every change).
    std::map<std::pair<int, uint32_t>, int> genericGroups;
    // The models whose mesh groups are all in genericGroups (the first time the game draws one of
    // them, all of its groups are added at once: what it draws next is there already).
    std::set<int> genericWhole;
    // How many copies of a model to have ready from the start (the game draws many of an effect at once, a crash's fire
    // and debris: more than there are makes the scene again, a hitch): the most any race wanted since EP1ReTraced started.
    // A character drawn more than once (standing by its pod and at its controls in the menu): the game lists one whole,
    // then the next, so which copy a part is of is how many times its parts have begun again. By each part's own count
    // or place, one not drawn (or two passing by each other) would join the hand of one to the arm of the other.
    struct CharacterCopies {
        std::map<int, std::pair<size_t, std::set<uint32_t>>> now; // model -> its copy being listed, the parts seen of it
        size_t of(int model, uint32_t node) {
            auto& [copy, parts] = now[model];
            if (!parts.insert(node).second) ++copy, parts = {node};
            return copy;
        }
    };
    std::map<int, int> mostCopies{{swe1r::EngineFireModel, 64}, {swe1r::RockShardModel, 32}, {swe1r::PodDebrisModel, 16}, {swe1r::PodDebrisModel2, 16}, {307, 8}, {308, 8}};
    std::vector<std::string> modelKinds; // each model's kind, read once
    // A racer's pod or cockpit (not an effect, whose copies come and go).
    auto isRacerModel = [&](int model) {
        return model >= 0 && size_t(model) < modelKinds.size() && (modelKinds[size_t(model)] == "Podd" || modelKinds[size_t(model)] == "MAlt");
    };
    auto firstCopies = [&](int model) {
        const auto found = mostCopies.find(model);
        return std::max(found == mostCopies.end() ? 1 : found->second, isRacerModel(model) ? 2 : 1); // (some of its parts are drawn twice)
    };
    std::map<int, std::vector<uint32_t>> modelGroupNodes; // each model's mesh groups in the file, read once
    std::set<int> genericLoaded; // models whose groups are in the scene (the game leaves them out)
    bool menuRacersAdded = false; // this menu scene has every racer's pod, cockpit and pilot (see below)
    // The engines' fire and smoke copies' materials (swe1r::EngineFireModel): their glow as loaded
    // (emission, emissionAverage; -1 = not yet seen), each frame's set from it (see copyLooks).
    // (then what was set last frame: a material that has other values was edited, its new ones the base)
    std::vector<std::array<float, 4>> fireGlow;
    bool genericDirty = false;
    uint64_t genericDirtyMs = 0;
    auto isCharacter = [&](int model) { return model >= 0 && size_t(model) < modelKinds.size() && modelKinds[size_t(model)] == "Pupp"; };
    const bool drawGameModels = true; // the game's pods and other models from what it draws (not built here)
    bool traceBinder = true;          // the pods' binder beam path traced (a light), else the game's
    bool detailedRacers = true;       // the other racers as their detailed pods, not the game's far bodies
    bool menuAtStart = true;          // the menu open at each start (its checkbox at the top turns it off)
    bool menuHint = true;             // in the game: the Alt+M hint at each start (the Keys tab turns it off)
    bool lampHint = true;             // in the game: the headlights are on and their key, said as each race starts
    // The content's data set: "" the data folder itself, else a folder in it (data\<name>\: another set of materials and
    // looks, to compare). From settings (the Looks tab chooses it, from the next start) or --data-set <name>.
    std::string dataSet, dataSetChosen;
    // The game's materials: what each was first seen with (scroll u, v, colour), and which it
    // animates (1 scroll, 2 colour).
    std::map<std::pair<int, uint32_t>, std::array<int16_t, 2>> materialFirstSeen;
    std::set<std::pair<int, uint32_t>> materialScrolls;
    bool menuScene = false;           // the scene is the game's menu's 3D (its models alone, no track)
    // The game paused (its pause menu): nothing it draws moves, so EP1ReTraced's clocks stop too (the
    // track's animations, scrolling textures, the heat haze's ripples, the clouds).
    bool gamePaused = false;
    // Photo mode (P in the game): the game stands still, EP1ReTraced flies about with its keys (held,
    // from the picture block's key events) and its mouse.
    bool photo = false;
    bool photoKeys[256]{};
    uint32_t photoKeysSeen = 0;
    int32_t photoMouseSeen[2] = {0, 0}, photoWheelSeen = 0;
    uint32_t gameKeysSeen = 0;
    bool replayPaused = false, replayHome = false, replayReadyLast = false;
    std::array<float, 4> menuPlace{}; // (the control channel's "ui")
    int replayStep = 0;       // frames to step (Left -1, Right +1)
    double replayJump = 0.0;  // seconds to jump (Shift+Left / Right)
    int replayHoldLeft = 0, replayHoldWait = 0;
    double replayClock = 0.0; // the recording's time being shown (watched at its own pace)
    std::string replayShotPath; // a picture asked for, saved at the end of this frame
    bool gameHdr = true; // inside the game: HDR when its display is in HDR
    // The bright light's glare (the sun, the fire, the glowing lights): how strong, from how bright
    // (1 = paper white), how wide (passes). Inside the game the sun is ours too (its disk, with the
    // glare): the game's sun sprites and their flares are hidden (their cover full).
    float glareStrength = 0.08f, glareThreshold = 4.0f, glareSize = 6.0f;
    // The materials' maps scaled at shading (part of the look): roughness, metallic, emission.
    float roughnessScale = 1.0f, metallicScale = 1.0f, emissionScale = 1.0f;
    int materialView = 0; // what the picture shows: 0 the path traced one, else one map (MATERIAL_VIEW_* in common.slang)
    // Its star: strength (0 = none), length (what is left one quarter-size texel along), points, angle (degrees).
    float streakStrength = 0.012f, streakLength = 0.9f, streakPoints = 6.0f, streakAngle = 15.0f;
    float sunThroughFog = 0.15f; // the least of the sun's disk the fog lets through
    bool ownSun = true;
    bool printTextureSets = false; // --swe1r-texture-sets: what the Textures tab's Select menu takes, then quit
    bool tagShot = false;   // F9 (standalone): the view tagged (tags\ next to the exe), to look at later
    bool photoShot = false; // F12 in photo mode: the picture saved (Pictures\EP1ReTraced)       // picture mode: the game's key events already given to the menu
    int32_t gameWheelSeen = 0;
    uint32_t gameButtonsSeen = 0;    // picture mode: the game's mouse buttons last frame (clicks pick)
    float pathTracedShare = 100.0f;  // the comparison (percent; the rest shows the game's own picture, or the classic one)
    // The game's own picture to compare with: inside the game with its camera. Elsewhere (EP1ReTraced on its own, a replay,
    // flying about in the game) EP1ReTraced draws the classic picture instead (the game's look: FrameConstants::classic),
    // for the comparison and the second recording.
    bool gamePicture = false;
    bool classicRecorded = false; // the last frame drawn put the classic picture into renderer.classicImage()
    // Its wipe (O / P in the game): the share animated to all the game's own picture or all EP1ReTraced's.
    struct Wipe {
        float seconds = 1.5f;   // how long it takes
        int easing = 1;         // 0 linear, 1 smooth, 2 smoother
        bool gameLeft = false;  // the game's own picture comes in from the left (else the right)
        int divider = 2;        // the line between, picture pixels (0: none)
    } wipe;
    bool wiping = false;
    float wipeFrom = 100.0f, wipeTo = 0.0f; // shares
    double wipeStart = 0.0;
    // The light streaks' flares as the game draws them: two sprites over the picture.
    bool gameFlares = true;
    MeshOccluder flareOccluder;      // the track's static geometry, for hiding them
    ImTextureID flareSprites[2]{};   // sprites 128 (the star) and 127 (the halo)
    float flareSpriteSize[2][2]{};
    float meshAlbedo = 1.0f; // albedo scale of the mesh scene
    bool gameSky = true;     // the track's own sky dome instead of the physical sky (--physical-sky)
    float gameSkyBrightness = 1.0f;
    float gameSkySun = 0.6f; // the physical sun's strength under the track's sky (the sky lights the scene too)
    bool sunFromSky = true;  // turn the sun towards where the track's sky is brightest (when the game has no sun there)
    bool sunFromGame = true; // the game's own sun for the track: its direction and colour
    bool secondSun = true;   // and its second one where it has one (Tatooine)
    float secondSunStrength = -1.0f; // relative to the first; < 0 = from the sprites' sizes
    float dayCycleSpeed = 0.1f; // hours per second: a full day in 4 minutes
    float cloudCoverage = 0.45f;
    float cloudSize = 70.0f;        // scene units per cloud feature (the physical sky)
    float cloudShadowStrength = 0.8f;
    bool windEnabled = true;
    float windSpeed = 5.0f;         // scene units per second (the clouds)
    float windDirectionDeg = 30.0f; // direction the clouds travel, 0 = east, 90 = north
    int stabilityFrames = 0;           // test: frame-to-frame change with a static camera, at exit
    // This computer's settings (the Settings tab's: DLSS, the denoiser, VSync, HDR...), from the
    // user's folder, EP1ReTraced on its own and inside the game apart; what the command line gives wins.
    ClientSettings clientSettings;
    PadFly padFly; // free fly with a controller (the Camera tab)
    PadLink padLink; // inside the game: the controller as the game's, its force feedback as rumble (the Controller tab)
    Recorder::Settings recordSettings; // video recordings (the Recording tab)
    {
        std::string path = ClientSettings::defaultPath();
        // (EP1RETRACED_SETTINGS in the environment: --settings, for an EP1ReTraced started by the game's DLL in tests)
        if (const char* settings = std::getenv("EP1RETRACED_SETTINGS"); settings && *settings) path = settings;
        bool hosted = false;
        for (int i = 1; i < argc; ++i) {
            if (std::strcmp(argv[i], "--settings") == 0 && i + 1 < argc) path = argv[i + 1];
            hosted |= std::strcmp(argv[i], "--swe1r-picture") == 0 || std::strcmp(argv[i], "--swe1r-picture-test") == 0 ||
                      std::strcmp(argv[i], "--swe1r-replay") == 0;
        }
        clientSettings.load(path, hosted ? "in the game" : "standalone");
        const ClientSettings& s = clientSettings;
        for (int m = 0; m < int(Streamline::UpscaleMode::Count); ++m)
            if (_stricmp(s.text("dlss").c_str(), Streamline::upscaleModeName(Streamline::UpscaleMode(m))) == 0)
                startUpscale = Streamline::UpscaleMode(m);
        startRayReconstruction = s.flag("rayReconstruction", startRayReconstruction);
        startDenoised = s.flag("denoiser", startDenoised);
        if (!s.text("frameGeneration").empty()) startFrameGen = s.flag("frameGeneration", true) ? 1 : 0;
        tracerShows = s.flag("tracerShows", tracerShows);
        if (!s.text("gameResolution").empty()) gameResolution = s.text("gameResolution");
        if (!s.text("gameWindowSize").empty()) gameWindowSize = s.text("gameWindowSize");
        gameMonitor = s.text("gameMonitor");
        gameWindowed = s.flag("gameWindowed", gameWindowed);
        vsync = s.flag("vsync", vsync);
        startBounces = uint32_t(std::clamp(int(s.number("bounces", float(startBounces))), 1, 16));
        startRelief = int(s.number("relief", float(startRelief)));
        startTextureFilter = int(s.number("textureFilter", float(startTextureFilter)));
        startParallaxSteps = int(s.number("parallaxSteps", float(startParallaxSteps)));
        if (s.text("hdr") == "1") forceHdr = true; // ("auto": as the display)
        else if (s.text("hdr") == "0") forceSdr = true;
        paperWhiteOverride = s.number("paperWhite", paperWhiteOverride);
        peakOverride = s.number("peak", peakOverride);
        if (!s.text("gamePace").empty()) gamePace = std::clamp(int(s.number("gamePace", float(gamePace))), 0, 2);
        else if (s.text("gameAtOurPace") == "0") gamePace = 0; // (before the choice of three)
        gameHdr = s.flag("gameHdr", gameHdr);
        ownSun = s.flag("ownSun", ownSun);
        detailedRacers = s.flag("detailedRacers", detailedRacers);
        menuAtStart = s.flag("menuAtStart", menuAtStart);
        menuHint = s.flag("menuHint", menuHint);
        lampHint = s.flag("headlightText", lampHint);
        dataSet = dataSetChosen = s.text("dataSet");
        controlChannel = s.flag("controlChannel", controlChannel);
        heatHazeOn = s.flag("heatHaze", heatHazeOn);
        heatHazeAmount = std::clamp(s.number("heatHazeAmount", heatHazeAmount), 0.0f, 4.0f);
        motionBlurTrack = std::clamp(s.number("motionBlurTrackShutter", motionBlurTrack), 0.0f, 360.0f);
        motionBlurPod = std::clamp(s.number("motionBlurPodShutter", motionBlurPod), 0.0f, 360.0f);
        motionBlurOn = s.flag("motionBlur", motionBlurOn);
        padFly.lookSpeed = std::clamp(s.number("padLookSpeed", padFly.lookSpeed), 0.2f, 6.0f);
        padFly.smoothing = std::clamp(s.number("padSmoothing", padFly.smoothing), 0.0f, 2.0f);
        padFly.curve = std::clamp(s.number("padCurve", padFly.curve), 1.0f, 4.0f);
        padFly.invertY = s.flag("padInvertY", padFly.invertY);
        padFly.chosen = s.text("padDevice");
        padLink.enabled = s.flag("padThroughTracer", padLink.enabled);
        padLink.rumbleStrength = std::clamp(s.number("rumbleStrength", padLink.rumbleStrength), 0.0f, 2.0f);
        padLink.triggerRumble = s.flag("triggerRumble", padLink.triggerRumble);
        padLink.adaptiveTriggers = s.flag("adaptiveTriggers", padLink.adaptiveTriggers);
        padLink.brakeFeel = std::clamp(s.number("padBrakeFeel", padLink.brakeFeel), 0.0f, 1.0f);
        padLink.hdHaptics = s.flag("hdHaptics", padLink.hdHaptics);
        padLink.hapticStrength = std::clamp(s.number("hapticStrength", padLink.hapticStrength), 0.0f, 2.0f);
        for (int a = 0; a < PadLink::Actions; ++a) padLink.setBindings(a, s.text(PadLink::actionKey(a)));
        if (s.text(PadLink::actionKey(PadLink::Headlight)).empty()) padLink.dropTakenInputs(PadLink::Headlight);
        for (int a = 0; a < PadLink::Analogs; ++a) {
            padLink.setAnalog(a, s.text(PadLink::analogKey(a)));
            padLink.analog[a].sensitivity = std::clamp(s.number((std::string(PadLink::analogKey(a)) + "Sensitivity").c_str(), 1.0f), 0.25f, 4.0f);
        }
        for (int c = 0; c < SWE1R_FFB_CATEGORIES; ++c) padLink.ffbGain[c] = std::clamp(s.number(PadLink::ffbKey(c), padLink.ffbGain[c]), 0.0f, 2.0f);
        padLink.deadzone = std::clamp(s.number("padDeadzone", padLink.deadzone), 0.0f, 0.4f);
        padLink.steerCurve = std::clamp(s.number("padSteerCurve", padLink.steerCurve), 0.5f, 3.0f);
        padLink.compensateGameDeadzone = s.flag("padSkipGameDeadzone", padLink.compensateGameDeadzone);
        padLink.boostPulse = s.flag("padBoostPulse", padLink.boostPulse);
        padLink.boostPulseStrength = std::clamp(s.number("padBoostPulseStrength", padLink.boostPulseStrength), 0.0f, 2.0f);
        padLink.ffbForceOn = s.flag("ffbForceOn", padLink.ffbForceOn);
        wipe.seconds = std::clamp(s.number("wipeSeconds", wipe.seconds), 0.1f, 10.0f);
        wipe.easing = std::clamp(int(s.number("wipeEasing", float(wipe.easing))), 0, 2);
        wipe.gameLeft = s.flag("wipeLeft", wipe.gameLeft);
        wipe.divider = std::clamp(int(s.number("wipeLine", float(wipe.divider))), 0, 16);
        Recorder::Settings& r = recordSettings;
        const std::string codec = s.text("recCodec");
        r.codec = codec == "h264" ? VideoCodec::H264 : codec == "av1" ? VideoCodec::AV1 : VideoCodec::H265;
        r.chroma444 = s.flag("rec444", r.chroma444);
        r.height = int(s.number("recHeight", float(r.height)));
        r.fps = uint32_t(std::clamp(s.number("recFps", float(r.fps)), 1.0f, 480.0f));
        r.variableRate = s.flag("recVariable", r.variableRate);
        r.lockTime = s.flag("recLockTime", r.lockTime);
        r.bitrateMbps = std::clamp(s.number("recBitrate", r.bitrateMbps), 0.5f, 1000.0f);
        r.gameAudio = s.flag("recAudio", r.gameAudio);
        r.withOriginal = s.flag("recOriginal", r.withOriginal);
        const std::string rate = s.text("recRate");
        r.rate = rate == "cbr" ? VideoEncoder::Config::Rate::CBR : rate == "qp" ? VideoEncoder::Config::Rate::ConstantQp : VideoEncoder::Config::Rate::VBR;
        r.maxBitrateMbps = std::clamp(s.number("recMaxBitrate", r.maxBitrateMbps), 0.5f, 2000.0f);
        r.qp = uint32_t(std::clamp(s.number("recQp", float(r.qp)), 0.0f, 255.0f));
        r.keyFrameSeconds = std::clamp(s.number("recKeySeconds", r.keyFrameSeconds), 0.1f, 60.0f);
        r.qualityLevel = uint32_t(std::clamp(s.number("recQuality", float(r.qualityLevel)), 0.0f, 16.0f));
        r.tuning = VideoEncoder::Config::Tuning(std::clamp(int(s.number("recTuning", float(int(r.tuning)))), 0, 4));
        r.bufferMs = uint32_t(std::clamp(s.number("recBufferMs", float(r.bufferMs)), 100.0f, 10000.0f));
        r.audioBitrate = uint32_t(std::clamp(s.number("recAudioBitrate", float(r.audioBitrate)), 96000.0f, 192000.0f));
    }
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) screenshotPath = argv[++i];
        else if (std::strcmp(argv[i], "--bounces") == 0 && i + 1 < argc) startBounces = uint32_t(std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--size") == 0 && i + 1 < argc) sizeGiven = sscanf_s(argv[++i], "%dx%d", &windowWidth, &windowHeight) == 2;
        else if (std::strcmp(argv[i], "--exposure") == 0 && i + 1 < argc) exposure = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--peak-nits") == 0 && i + 1 < argc) peakOverride = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--paper-white") == 0 && i + 1 < argc) paperWhiteOverride = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--hdr") == 0) forceHdr = true, forceSdr = false; // (over the saved setting)
        else if (std::strcmp(argv[i], "--sdr") == 0) forceSdr = true, forceHdr = false;
        else if (std::strcmp(argv[i], "--settings") == 0 && i + 1 < argc) ++i; // (read above)
        else if (std::strcmp(argv[i], "--raw") == 0) startDenoised = false;
        else if (std::strcmp(argv[i], "--quit-after") == 0 && i + 1 < argc) quitAfterSeconds = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--fg") == 0) startFrameGen = 1;
        else if (std::strcmp(argv[i], "--no-fg") == 0) startFrameGen = 0;
        else if (std::strcmp(argv[i], "--no-vsync") == 0) vsync = false;
        else if (std::strcmp(argv[i], "--no-rr") == 0) startRayReconstruction = false;
        else if (std::strcmp(argv[i], "--time") == 0 && i + 1 < argc) timeOfDay = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--day-cycle") == 0) dayCycle = true;
        else if (std::strcmp(argv[i], "--menu") == 0) startMenuOpen = true;
        else if (std::strcmp(argv[i], "--no-follow") == 0) followGame = false;
        else if (std::strcmp(argv[i], "--no-input") == 0) noInput = true;
        else if (std::strcmp(argv[i], "--data-set") == 0 && i + 1 < argc) dataSet = argv[++i];
        else if (std::strcmp(argv[i], "--control") == 0 && i + 1 < argc) controlPort = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--smoke-batch") == 0 && i + 1 < argc) smokeDir = argv[++i], noInput = true;
        else if (std::strcmp(argv[i], "--smoke-tracks") == 0 && i + 1 < argc) {
            for (const char* p = argv[++i]; *p;) {
                char* end = nullptr;
                const long v = std::strtol(p, &end, 10);
                if (end == p) { ++p; continue; }
                smokeTracks.push_back(int(v));
                p = end;
            }
        }
        else if (std::strcmp(argv[i], "--stats") == 0) showStats = true;
        else if (std::strcmp(argv[i], "--record") == 0) startRecording = true;
        else if (std::strcmp(argv[i], "--record-codec") == 0 && i + 1 < argc) recordCodecArg = argv[++i];
        else if (std::strcmp(argv[i], "--record-444") == 0) record444Arg = true;
        else if (std::strcmp(argv[i], "--record-qp") == 0 && i + 1 < argc) recordQpArg = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--record-audio-pid") == 0 && i + 1 < argc) recordAudioPid = uint32_t(std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--menu-tab") == 0 && i + 1 < argc) {
            startTab = argv[++i], startMenuOpen = true;
            if (const size_t slash = startTab.find('/'); slash != std::string::npos)
                startMapTab = startTab.substr(slash + 1), startTab.resize(slash);
        }
        else if (std::strcmp(argv[i], "--swe1r-texture") == 0 && i + 1 < argc) startTexture = std::atoi(argv[++i]), startMenuOpen = true;
        else if (std::strcmp(argv[i], "--swe1r") == 0 && i + 1 < argc) swe1rModel = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--material-selftest") == 0) return material::selfTest() ? 0 : 1;
        else if (std::strcmp(argv[i], "--swe1r-texture-sets") == 0) printTextureSets = true;
        else if (std::strcmp(argv[i], "--material-view") == 0 && i + 1 < argc) materialView = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--swe1r-model") == 0 && i + 1 < argc) viewModel = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--swe1r-dir") == 0 && i + 1 < argc) swe1rDir = argv[++i];
        else if (std::strcmp(argv[i], "--swe1r-tint") == 0 && i + 1 < argc) meshTint = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--physical-sky") == 0) gameSky = false;
        else if (std::strcmp(argv[i], "--swe1r-all-streaks") == 0) allLightStreaks = true;
        else if (std::strcmp(argv[i], "--swe1r-one-sun") == 0) secondSun = false;
        else if (std::strcmp(argv[i], "--swe1r-pod") == 0 && i + 1 < argc) swe1rPod = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--swe1r-view-start") == 0) swe1rViewStart = true;
        else if (std::strcmp(argv[i], "--swe1r-no-fog") == 0) fogOn = false;
        else if (std::strcmp(argv[i], "--swe1r-no-looks") == 0) useLooks = false;
        else if (std::strcmp(argv[i], "--swe1r-heat") == 0 && i + 1 < argc) heatHaze = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--swe1r-fog") == 0 && i + 4 < argc) { // visibility thickness sun forward
            fogVisibility = float(std::atof(argv[++i]));
            fogThickness = float(std::atof(argv[++i]));
            fogSun = float(std::atof(argv[++i]));
            fogForward = float(std::atof(argv[++i]));
        }
        else if (std::strcmp(argv[i], "--swe1r-picture") == 0) pictureOut = true;
        else if (std::strcmp(argv[i], "--hidden") == 0) hidden = true;
        else if (std::strcmp(argv[i], "--swe1r-window") == 0 && i + 1 < argc)
            gameWindow = reinterpret_cast<void*>(uintptr_t(std::strtoull(argv[++i], nullptr, 16)));
        else if (std::strcmp(argv[i], "--swe1r-replay") == 0 && i + 1 < argc) replayPath = argv[++i];
        else if (std::strcmp(argv[i], "--swe1r-picture-name") == 0 && i + 1 < argc) pictureName = argv[++i];
        // (from the DLL: the game's process, watched from the start; its GPU, used by EP1ReTraced too)
        else if (std::strcmp(argv[i], "--swe1r-game-pid") == 0 && i + 1 < argc) gamePid = uint32_t(std::strtoul(argv[++i], nullptr, 10));
        else if (std::strcmp(argv[i], "--swe1r-adapter") == 0 && i + 1 < argc) {
            unsigned long low = 0, high = 0;
            if (sscanf_s(argv[++i], "%lx:%lx", &low, &high) == 2) {
                const uint32_t parts[2] = {uint32_t(low), uint32_t(high)}; // (a LUID: LowPart, HighPart)
                std::memcpy(gameLuid, parts, sizeof(gameLuid));
                gameLuidGiven = true;
            }
        }
        else if (std::strcmp(argv[i], "--replay-from") == 0 && i + 1 < argc) replayFrom = argv[++i];
        else if (std::strcmp(argv[i], "--replay-shots") == 0 && i + 1 < argc) replayShotList = argv[++i];
        else if (std::strcmp(argv[i], "--replay-out") == 0 && i + 1 < argc) replayOut = argv[++i];
        else if (std::strcmp(argv[i], "--replay-hold") == 0 && i + 1 < argc) replayHold = std::max(1, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--replay-moving") == 0) replayMoving = true; // (pictures while moving: motion blur)
        else if (std::strcmp(argv[i], "--replay-speed") == 0 && i + 1 < argc) replaySpeed = std::max(1, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--swe1r-picture-test") == 0) pictureOut = pictureTest = true;
        else if (std::strcmp(argv[i], "--swe1r-sun") == 0 && i + 1 < argc) gameSkySun = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--fov") == 0 && i + 1 < argc) startFov = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--up") == 0 && i + 3 < argc) {
            for (int k = 0; k < 3; ++k) startUp[k] = float(std::atof(argv[++i]));
            hasUp = true;
        }
        else if ((std::strcmp(argv[i], "--eye") == 0 || std::strcmp(argv[i], "--look") == 0) && i + 3 < argc) {
            float* v = std::strcmp(argv[i], "--eye") == 0 ? startEye : startLook;
            hasEye = hasEye || v == startEye;
            for (int k = 0; k < 3; ++k) v[k] = float(std::atof(argv[++i]));
        }
        else if (std::strcmp(argv[i], "--clouds") == 0 && i + 1 < argc) cloudCoverage = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--cloud-size") == 0 && i + 1 < argc) cloudSize = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--wind") == 0 && i + 1 < argc) windSpeed = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--wind-dir") == 0 && i + 1 < argc) windDirectionDeg = float(std::atof(argv[++i]));
        else if (std::strcmp(argv[i], "--no-wind") == 0) windEnabled = false;
        else if (std::strcmp(argv[i], "--stability") == 0 && i + 1 < argc) stabilityFrames = std::atoi(argv[++i]);
        else if (std::strcmp(argv[i], "--dlss") == 0 && i + 1 < argc) {
            const char* name = argv[++i];
            for (int m = 0; m < int(Streamline::UpscaleMode::Count); ++m) {
                if (_stricmp(name, Streamline::upscaleModeName(Streamline::UpscaleMode(m))) == 0) {
                    startUpscale = Streamline::UpscaleMode(m);
                }
            }
        }
    }

    // The game's files: installed with it (in <game>\ep1-retraced\app), its data folder two up; else
    // the Steam install's.
    if (swe1rDir.empty()) {
        swe1rDir = swe1r::defaultDataDir();
        if (const char* base = SDL_GetBasePath()) {
            for (const char* up : {"../../data/lev01", "../data/lev01"}) {
                const std::filesystem::path dir = std::filesystem::path(base) / up;
                if (std::filesystem::exists(dir / "out_modelblock.bin")) {
                    swe1rDir = std::filesystem::weakly_canonical(dir).string();
                    break;
                }
            }
        }
    }

    // A recording: its tags, where it starts, the pictures asked for; the window at the game's size.
    swe1r::Replay replay;
    const bool replaying = !replayPath.empty();
    if (startFrameGen < 0) startFrameGen = noInput || hidden || replaying || screenshotPath ? 0 : 1;
    const bool replayFollowsHost = replaying && pictureOut; // (the DLL's player says which frame)
    std::vector<std::pair<size_t, std::string>> replayShots; // frame, name
    size_t replayShotNext = 0;
    // The next picture asked for, at the end of this frame: named after its position in the recording.
    auto takeReplayShot = [&] {
        const auto& shot = replayShots[replayShotNext++];
        std::string file = shot.second;
        for (char& c : file)
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '+' && c != '_') c = '_';
        replayShotPath = (std::filesystem::path(replayOut) / (file + ".png")).string();
    };
    if (replaying) {
        std::string error;
        if (!replay.open(replayPath, error)) {
            std::fprintf(stderr, "Replay: %s\n", error.c_str());
            return 1;
        }
        const Swe1rCaptureHeader& h = replay.header();
        std::printf("Replay: %s, %zu frames (%.1f s), %ux%u\n", replayPath.c_str(), replay.frameCount(),
                    replay.time(replay.frameCount() - 1), h.width, h.height);
        for (const swe1r::Replay::Tag& t : replay.tags())
            std::printf("Replay: tag %-14s frame %6u  %7.2f s%s\n", t.name.c_str(), t.frame, replay.time(t.frame), t.manual ? "  (F9)" : "");
        if (!sizeGiven && h.width && h.height) windowWidth = int(h.width), windowHeight = int(h.height);
        if (!replayFrom.empty()) {
            const long long from = replay.find(replayFrom);
            if (from < 0) {
                std::fprintf(stderr, "Replay: no %s\n", replayFrom.c_str());
                return 1;
            }
            replay.go(replay.sessionStart(size_t(from)));
        }
        for (size_t at = 0; at <= replayShotList.size() && !replayShotList.empty();) {
            size_t comma = replayShotList.find(',', at);
            if (comma == std::string::npos) comma = replayShotList.size();
            const std::string name = replayShotList.substr(at, comma - at);
            at = comma + 1;
            if (name.empty()) continue;
            const long long frame = replay.find(name);
            if (frame < 0) std::fprintf(stderr, "Replay: no %s, no picture there\n", name.c_str());
            else replayShots.push_back({size_t(frame), name});
        }
        if (replayOut.empty()) replayOut = replayPath.substr(0, replayPath.find_last_of('.')) + "_shots";
        if (!replayShots.empty()) {
            std::error_code ignored;
            std::filesystem::create_directories(replayOut, ignored);
        }
    }
    // Behaves as inside the game (its picture's look, its menus' 3D, photo mode): in it, or replaying it.
    const bool gameHosted = pictureOut || replaying;

    // Streamline must be initialized before any Vulkan call.
    Streamline streamline;
    // Inside the game EP1ReTraced presents only when it shows the game's frames itself (its frame
    // generation, Reflex and PCL live on presents).
    const bool hostWanted = pictureOut && gameWindow && tracerShows;
    streamline.init(!pictureOut || hostWanted);

    // (Inside the game EP1ReTraced's window is hidden, never focused: the controller still flies photo mode.)
    if (pictureOut) SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    // Inside the game it has no window to show: its pictures go into the game's.
    SDL_Window* window = SDL_CreateWindow("EP1ReTraced", windowWidth, windowHeight,
                                          SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                                              (pictureOut || hidden ? SDL_WINDOW_HIDDEN : 0));
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        return 1;
    }
    keepFullSpeed();
    // --size is in pixels; SDL sizes windows in points, so undo the display scale.
    float pixelDensity = SDL_GetWindowPixelDensity(window);
    if (pixelDensity > 1.0f) {
        SDL_SetWindowSize(window, int(float(windowWidth) / pixelDensity), int(float(windowHeight) / pixelDensity));
        SDL_SyncWindow(window);
    }
    // Inside the game: the window of EP1ReTraced's own in the game's, where it shows the game's frames.
    HostWindow hostWindow;
    const bool hostPresents = hostWanted && hostWindow.create(gameWindow);
    Gpu gpu;
    if (!gpu.init(window, streamline.instanceProcAddr(), pictureOut && gameLuidGiven ? gameLuid : nullptr,
                  hostPresents ? hostWindow.hwnd() : nullptr))
        return 1;
    streamline.onDeviceCreated(gpu.physicalDevice);
    int width = 0, height = 0;
    SDL_GetWindowSizeInPixels(window, &width, &height);
    if (hostPresents) hostWindow.size(width, height);
    auto queryHdr = [&] {
        DisplayHdr hdr = queryDisplayHdr(window);
        if (paperWhiteOverride > 0.0f) hdr.paperWhiteNits = paperWhiteOverride;
        if (peakOverride > 0.0f) hdr.peakNits = peakOverride;
        hdr.peakNits = std::max(hdr.peakNits, hdr.paperWhiteNits);
        return hdr;
    };
    DisplayHdr displayHdr = queryHdr();
    bool wantHdr = (displayHdr.enabled || forceHdr) && !forceSdr; // default to HDR when Windows HDR is on
    int hdrChoice = forceSdr ? 0 : forceHdr ? 1 : -1; // the user's (saved, or --hdr / --sdr); -1: as the display
    bool wantFrameGen = startFrameGen > 0 && streamline.frameGenSupported();
    // Into the game: its 8-bit SDR picture, and no frames of EP1ReTraced's own to make up.
    if (gameHosted) {
        wantHdr = replaying && !pictureOut && forceHdr; // (--hdr: a recording's flight filmed in HDR10)
        if (!hostPresents) wantFrameGen = false; // (its frame generation only where it shows the frames)
    }
    streamline.setFrameGenLoaded(wantFrameGen); // decides whether SL wraps the swapchain
    // (inside the game the window is hidden and only presented empty: never waiting for the display)
    if (!gpu.createSwapchain(uint32_t(width), uint32_t(height), wantHdr, vsync && (!pictureOut || hostPresents))) return 1;

    // Nothing asked for: the first race (Boonta Training Course), from the pod's place at the start.
    if (swe1rModel < 0 && viewModel < 0 && !gameHosted && std::filesystem::exists(std::filesystem::path(swe1rDir) / "out_modelblock.bin")) {
        swe1rModel = 115;
        swe1rViewStart = true;
    }

    Renderer renderer;
    if (!renderer.init(gpu, streamline, std::string(SDL_GetBasePath()) + "shaders/")) return 1;
    renderer.setTextureFilter(startTextureFilter);
    Recorder recorder;
    const bool recorderReady = recorder.init(gpu, std::string(SDL_GetBasePath()) + "shaders");
    // Inside the game, with Recorder::Settings::withOriginal: the game's own picture, a second file
    // beside the first (<name>_original.mp4), started and stopped with it.
    Recorder recorderOriginal;
    const bool recorderOriginalReady = recorderOriginal.init(gpu, std::string(SDL_GetBasePath()) + "shaders", 1);
    // DLSS off means no DLSS at all: Ray Reconstruction would turn it into DLAA.
    renderer.setPresenting(!pictureOut);
    renderer.setPresentEmpty(pictureOut && !hostPresents); // (Streamline's bookkeeping runs at presents)
    renderer.setUiBlended(!pictureOut); // inside the game the menu goes over everything the game draws
    renderer.setUpscaleMode(startUpscale, startRayReconstruction && startUpscale != Streamline::UpscaleMode::Off);
    swe1r::PictureLink pictureLink;
    if (!pictureName.empty()) pictureLink.setName(pictureName);
    if (wantFrameGen) streamline.setFrameGen(true);
    auto printUpscaler = [&] {
        VkExtent2D render = renderer.renderExtent();
        std::printf("Upscaler: %s%s (render %ux%u -> %dx%d), frame generation %s\n",
                    renderer.rayReconstruction() ? "DLSS Ray Reconstruction, " : "",
                    renderer.upscaleMode() == Streamline::UpscaleMode::Off
                        ? "off"
                        : Streamline::upscaleModeName(renderer.upscaleMode()),
                    render.width, render.height, width, height, streamline.frameGenEnabled() ? "on" : "off");
    };
    printUpscaler();

    Ui ui;
    if (!ui.init(gpu, window)) std::printf("ImGui failed to initialize; the F10 menu is unavailable\n");
    // A page or folder a button of the menu opens. Inside the game, once the game (in front) has let it come to the front.
    std::string outsideUrl;
    uint64_t outsideSince = 0;
    auto openOutside = [&](const std::string& url) {
        outsideUrl = url;
        outsideSince = SDL_GetTicks();
        if (pictureOut) pictureLink.requestFront();
    };
    // The menu at each start, unless turned off; not in a tool's run (tests, movies, a capture played again). Inside
    // the game the DLL opens it, once the game runs (below).
    bool menuDue = menuAtStart && !noInput && !hidden && !replaying && controlPort <= 0;
    bool menuOpen = startMenuOpen || (menuDue && !gameHosted);
    // On the shortcuts then (the Keys tab), which is not remembered as the tab last shown.
    bool menuFromStart = menuDue && startTab.empty();
    if (menuFromStart) startTab = "Keys";
    // The left Alt held: the menu open while it is (to look at the keys or click in it), on its
    // own tab (the Keys tab, or the one last chosen that way); the menu opened as usual keeps its own.
    bool menuHeld = false;
    std::string normalTab, heldTab = "Keys", shownTab;
    bool menuWasOpen = false;

    // SWE1R track: its footprint centred on the map, its lowest point just above the floor.
    float meshMin[3]{}, meshMax[3]{};
    // Which of its textures glow: chosen by hand (the game's data does not say), kept in the
    // repository and saved back there from the menu.
    // The data folder beside the exe (as installed); else, built in the repository (build\release),
    // the repository's own, found from the exe (no build machine's path in it); else beside the
    // exe all the same (made when saved).
    // (the data folder: its own files, or a data set's in a folder of it)
    const std::string dataBase = [] {
        const char* base = SDL_GetBasePath();
        const std::filesystem::path exeDir = base ? utf8Path(base) : std::filesystem::current_path();
        std::filesystem::path dir = exeDir / "data";
        if (!std::filesystem::is_directory(dir)) {
            std::filesystem::path up = exeDir;
            for (int i = 0; i < 3 && up.has_parent_path() && up.parent_path() != up; ++i) {
                up = up.parent_path();
                if (std::filesystem::is_directory(up / "data") && std::filesystem::exists(up / "CMakeLists.txt")) {
                    dir = up / "data";
                    break;
                }
            }
        }
        return dir.string();
    }();
    if (dataSet == "." || dataSet == ".." || dataSet.find_first_of("\\/:") != std::string::npos) dataSet.clear(); // (a folder's name only)
    if (!dataSet.empty()) {
        std::error_code ignored;
        std::filesystem::create_directories(utf8Path(dataBase) / dataSet, ignored);
        std::printf("SWE1R: data set %s (data\\%s)\n", dataSet.c_str(), dataSet.c_str());
    }
    auto dataFile = [&](const char* name) {
        const std::filesystem::path dir = utf8Path(dataBase);
        return ((dataSet.empty() ? dir : dir / dataSet) / name).string(); // (UTF-8: the exe's code page, see ep1retraced.manifest)
    };
    const std::string materialPath = dataFile("swe1r_material.json");
    MaterialTable materialTable;
    UseTable materialUses; // the uses' (mesh groups') own settings, over their textures'
    MaterialPresets materialPresets; // named settings, and the textures linked to each
    // A file there that could not be read (a hand edit gone wrong): never saved over (the edits made
    // here would replace all of it), until it reads again.
    std::string materialSaveBlocked;
    if (std::string error; !material::load(materialPath, materialTable, materialUses, materialPresets, error)) {
        std::printf("SWE1R: %s\n", error.c_str());
        if (std::filesystem::exists(utf8Path(materialPath)))
            materialSaveBlocked = (error.rfind(materialPath, 0) == 0 ? "swe1r_material.json" + error.substr(materialPath.size()) : error) +
                                  ": fix it (or move it away) and start EP1ReTraced again; Save would replace it";
    }
    // An update installed over a file edited here leaves its own beside it (.new, see ep1retraced.iss):
    // what it has that this one has not (textures never set here) taken from it; this one's own kept.
    if (materialSaveBlocked.empty()) {
        const std::string updated = materialPath + ".new";
        MaterialTable newTable;
        UseTable newUses;
        MaterialPresets newPresets;
        std::string error;
        if (std::filesystem::exists(utf8Path(updated)) && material::load(updated, newTable, newUses, newPresets, error)) {
            int added = 0;
            std::set<std::string> presetsTaken;
            for (const auto& [texture, params] : newTable) {
                if (materialTable.count(texture)) continue;
                materialTable[texture] = params;
                if (newUses.count(texture) && !materialUses.count(texture)) materialUses[texture] = newUses[texture];
                // Linked to a preset this file has not: the preset taken too, the link kept. (One this
                // file has under that name may differ: the texture then keeps its settings, unlinked.)
                if (const auto link = newPresets.links.find(texture); link != newPresets.links.end()) {
                    const std::string& name = link->second;
                    if (!materialPresets.presets.count(name) && newPresets.presets.count(name)) {
                        materialPresets.presets[name] = newPresets.presets[name];
                        presetsTaken.insert(name);
                    }
                    if (presetsTaken.count(name)) {
                        materialPresets.links[texture] = name;
                        if (newPresets.own.count(texture)) materialPresets.own[texture] = newPresets.own[texture];
                    }
                }
                ++added;
            }
            if (added) std::printf("SWE1R: %d texture setting(s) from the update (swe1r_material.json.new) added (Save keeps them)\n", added);
        }
    }
    // The light streaks glow unless the table says otherwise (an entry of its own).
    if (!materialTable.count(swe1r::LightStreakTexture)) {
        MaterialParams& streaks = materialTable[swe1r::LightStreakTexture];
        streaks.emissive.outMax = 1.0f;
        streaks.emissiveMultiplier = 30.0f;
    }
    // The pods' exhaust smoke does not glow unless the table says so (their fire is texture 117 and
    // 116 in the engines, chosen like any texture).
    // How the light streaks look (colour from one of the game's flare sprites, size): part of the
    // track's look.
    swe1r::LightStreakLook streakLook;
    bool streakEdited = false; // in the menu, not yet applied to the track
    // How each track looks (fog, sun, sky, exposure): saved per track, applied when it loads.
    const std::string lookPath = dataFile("swe1r_looks.txt");
    swe1r::LookFile looks;
    // (not loaded, --swe1r-no-looks, or not readable: never saved over, Save would keep one look only)
    std::string looksSaveBlocked;
    if (!useLooks) looksSaveBlocked = "the looks were not loaded (--swe1r-no-looks): Save would replace swe1r_looks.txt";
    else if (!looks.load(lookPath) && std::filesystem::exists(utf8Path(lookPath)))
        looksSaveBlocked = "swe1r_looks.txt could not be read: Save would replace it";
    if (useLooks && looksSaveBlocked.empty()) {
        // (an update's own beside it, as for the materials: what it has that this one has not)
        swe1r::LookFile updated;
        if (updated.load(lookPath + ".new"))
            if (const int added = looks.addMissing(updated))
                std::printf("SWE1R: %d look setting(s) from the update (swe1r_looks.txt.new) added (Save keeps them)\n", added);
    }
    // The track's placed lights (its look's lightN), and their editing in the Looks tab: the one selected (-1 none),
    // the next one's settings (the last edited), placing by clicks, the next click moving the selected one.
    std::vector<LevelLight> levelLights;
    LevelLight lightTemplate;
    int selectedLight = -1;           // the one edited (the anchor of a shift-click), -1 none
    std::set<int> lightSelection;     // all those selected (selectedLight among them)
    bool editLights = false, moveLightNext = false;
    // A light clicked (its mark, or in the list): alone; with Ctrl in or out of the selection; with Shift every one
    // from the anchor to it (in the list's order).
    auto clickLight = [&](int i) {
        const ImGuiIO& io = ImGui::GetIO();
        if (io.KeyShift && selectedLight >= 0) {
            if (!io.KeyCtrl) lightSelection.clear();
            for (int k = std::min(selectedLight, i); k <= std::max(selectedLight, i); ++k) lightSelection.insert(k);
        } else if (io.KeyCtrl) {
            if (lightSelection.erase(i)) {
                if (selectedLight == i) selectedLight = lightSelection.empty() ? -1 : *lightSelection.begin();
            } else {
                lightSelection.insert(i);
                selectedLight = i;
            }
        } else {
            lightSelection = {i};
            selectedLight = i;
        }
        if (selectedLight >= 0 && selectedLight < int(levelLights.size())) lightTemplate = levelLights[size_t(selectedLight)];
        moveLightNext = false;
    };
    auto saveLooks = [&]() {
        if (!looksSaveBlocked.empty()) {
            std::printf("SWE1R: looks not saved: %s\n", looksSaveBlocked.c_str());
            return false;
        }
        if (looks.save(lookPath)) return true;
        std::printf("SWE1R: could not write %s\n", lookPath.c_str());
        return false;
    };
    swe1r::LookBinding look;
    look.add("exposure", &exposure);
    look.add("eyeAdaptation", &eyeAdaptation);
    look.add("eyeAdaptationMax", &adaptationMax);
    look.add("darkLamp", &darkLamp);
    look.add("timeOfDay", &timeOfDay);
    look.add("fog", &fogOn);
    look.add("fogColour", fogColour, 3);
    look.add("fogVisibility", &fogVisibility);
    look.add("fogThickness", &fogThickness);
    look.add("fogSun", &fogSun);
    look.add("fogForward", &fogForward);
    look.add("fogGlow", &fogGlow);
    look.add("vertexHue", &vertexHue);
    look.add("vertexTint", &meshTint);
    look.add("albedo", &meshAlbedo);
    look.add("trackSky", &gameSky);
    look.add("skyBrightness", &gameSkyBrightness);
    look.add("skySun", &gameSkySun);
    look.add("gameSun", &sunFromGame);
    look.add("secondSun", &secondSun);
    look.add("secondSunStrength", &secondSunStrength);
    look.add("sunFromSky", &sunFromSky);
    look.add("heatHaze", &heatHaze);
    look.add("heatSpeed", &heatSpeed);
    look.add("glare", &glareStrength);
    look.add("glareFrom", &glareThreshold);
    look.add("glareSize", &glareSize);
    look.add("streaks", &streakStrength);
    look.add("streakLength", &streakLength);
    look.add("streakPoints", &streakPoints);
    look.add("streakAngle", &streakAngle);
    look.add("sunThroughFog", &sunThroughFog);
    look.add("roughnessScale", &roughnessScale);
    look.add("metallicScale", &metallicScale);
    look.add("emissionScale", &emissionScale);
    look.add("lightStreakSprite", &streakLook.sprite);
    look.add("lightStreakSprite2", &streakLook.sprite2);
    look.add("lightStreakSize", &streakLook.radius);
    look.add("lightStreakOwnColour", &streakLook.customColor);
    look.add("lightStreakColour", streakLook.color, 3);
    // The look as it shows (its settings and the track's lights), as saved and compared.
    auto captureLook = [&]() {
        swe1r::LookFile::Section section = look.capture();
        levellights::write(levelLights, section);
        return section;
    };
    const swe1r::LookFile::Section builtInLook = look.capture(); // (with the options' values)
    std::vector<swe1r::TrackInfo> swe1rTrackTable = swe1r::readTrackTable(swe1rDir);
    // A track's planet (its look's middle layer), -1 none.
    auto planetOf = [&](int model) {
        const swe1r::TrackInfo* t = model >= 0 ? swe1r::findTrack(swe1rTrackTable, model) : nullptr;
        return t ? t->planet : -1;
    };
    static const char* const planetNames[8] = {"Tatooine", "Ando Prime", "Aquilaris", "Ord Ibanna", "Baroo", "Mon Gazza", "Oovo IV", "Malastare"};
    // What a track's look is under its own section: the default, then its planet's.
    auto lookBelowTrack = [&](int model) {
        swe1r::LookFile::Section below = builtInLook;
        if (useLooks) {
            for (const auto& [k, v] : looks.defaults()) below[k] = v;
            if (const int p = planetOf(model); p >= 0)
                for (const auto& [k, v] : looks.planet(p)) below[k] = v;
        }
        return below;
    };
    // Only what differs from `below` (a layer saves what it changes).
    auto differing = [](const swe1r::LookFile::Section& s, const swe1r::LookFile::Section& below) {
        swe1r::LookFile::Section out;
        for (const auto& [k, v] : s) {
            const auto it = below.find(k);
            if (it == below.end() || it->second != v) out[k] = v;
        }
        return out;
    };
    int lookModel = -1;             // the track whose look is applied
    bool lookFreshlyApplied = false; // applied with a scene's load: the frame's settings changed
    swe1r::LookFile::Section lookApplied; // as applied or saved: the menu tells changes from it
    auto applyLook = [&](int model) {
        look.apply(builtInLook);
        if (useLooks) {
            look.apply(looks.defaults());
            if (const int p = planetOf(model); p >= 0) look.apply(looks.planet(p));
            if (model >= 0) look.apply(looks.track(model));
        }
        if (!pictureLook.empty() && model == pictureLookModel) look.apply(pictureLook); // (--from-picture: its look)
        // Its placed lights: its own section's (none from the default).
        levelLights = model >= 0 && looks.hasTrack(model) ? levellights::read(looks.track(model)) : std::vector<LevelLight>{};
        if (!pictureLook.empty() && model == pictureLookModel && pictureLook.count("light1")) levelLights = levellights::read(pictureLook);
        if (!levelLights.empty()) std::printf("SWE1R: %zu placed light%s (the track's look)\n", levelLights.size(), levelLights.size() == 1 ? "" : "s");
        selectedLight = -1;
        lightSelection.clear();
        moveLightNext = false;
        lookApplied = captureLook();
    };
    // The game's track table, from its exe (which tracks show light flares, planets...).
    std::vector<swe1r::GameSun> swe1rSuns; // the loaded track's
    // The racers and how their pods go together, also from the exe.
    std::vector<swe1r::RacerInfo> swe1rRacers = swe1r::readRacers(swe1rDir);
    if (swe1rRacers.empty()) std::printf("SWE1R: could not read the racers from SWEP1RCR.EXE\n");
    if (swe1rTrackTable.empty()) std::printf("SWE1R: could not read the track table from SWEP1RCR.EXE\n");
    ImTextureID streakPreview{};
    int streakPreviewSprite = -1;
    MeshScene meshScene; // the loaded track, for picking surfaces and editing emission
    // Its animation: moving parts and scrolling textures, on their own clock.
    bool meshAnimate = true;
    float meshAnimTime = 0.0f;
    // The track's animated nodes where the game last drew them (see MeshScene::animate).
    std::vector<MeshNodePlace> gameNodes;
    int gameTrackModel = -1; // the track the game races on, -1 = none
    std::vector<std::array<float, 12>> meshTransforms; // per group, this frame (MeshScene::animate)
    // The texture being edited, picked by clicking the scene with the SWE1R tab open.
    int selectedTexture = -1;
    ImTextureID selectedPreview{};
    // Textures chosen with Alt+click (or "Add to the selection"), kept while EP1ReTraced runs (not saved):
    // while the picked texture is one of them, each edit goes to all of them (a track's variants of
    // one texture), field by field (their other settings stay theirs).
    std::set<int> textureSelection;
    // The selection's texture under the cursor (this frame's menu), shown in its colour; and the one shown now.
    int hoveredTexture = -1;
    // A texture's own colour (sRGB, 0..1) when the editor shows where it is, from its number alone.
    // In OKLCH (Ottosson's OKLab in polar form), where colours of one lightness look equally bright
    // whatever their hue (unlike HSV: its yellows glare, its blues sink, its greens look alike): the
    // hue the golden ratio of a turn on from the previous number's (neighbours far apart, the
    // circle filled evenly), and one of three lightnesses in turn, so that two of close hues still
    // differ. Its chroma lowered until it is a colour sRGB can show.
    auto textureColour = [](int texture) {
        const uint32_t n = uint32_t(texture);
        const float hue = std::fmod(float(n) * 0.6180339887f, 1.0f) * 6.2831853f;
        static const float lightness[3] = {0.72f, 0.56f, 0.86f};
        const float L = lightness[n % 3];
        float rgb[3] = {};
        for (float C = 0.2f; C > 0.0f; C -= 0.01f) {
            const float a = C * std::cos(hue), b = C * std::sin(hue);
            const float l = L + 0.3963377774f * a + 0.2158037573f * b;
            const float m = L - 0.1055613458f * a - 0.0638541728f * b;
            const float s = L - 0.0894841775f * a - 1.2914855480f * b;
            const float l3 = l * l * l, m3 = m * m * m, s3 = s * s * s;
            rgb[0] = 4.0767416621f * l3 - 3.3077115913f * m3 + 0.2309699292f * s3;
            rgb[1] = -1.2684380046f * l3 + 2.6097574011f * m3 - 0.3413193965f * s3;
            rgb[2] = -0.0041960863f * l3 - 0.7034186147f * m3 + 1.7076147010f * s3;
            if (std::min({rgb[0], rgb[1], rgb[2]}) >= 0.0f && std::max({rgb[0], rgb[1], rgb[2]}) <= 1.0f) break;
        }
        auto encode = [](float v) {
            v = std::clamp(v, 0.0f, 1.0f);
            return v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
        };
        return ImVec4(encode(rgb[0]), encode(rgb[1]), encode(rgb[2]), 1.0f);
    };
    // The eyedroppers: 1..4 a map's key colour (roughness, metallic, emissive, height), 5 the
    // emission tint; the next click on a texture (in the scene or on its preview) takes its texel's
    // colour.
    int eyedropper = 0;
    uint32_t pickedTexel = 0; // the last scene pick's texel (RGBA8 sRGB)
    bool texturesTabOpen = false; // last frame: clicks in the scene pick a texture
    bool materialUnsaved = false; // the controls apply at once; only Save writes the whole table to the file
    // The table as the file has it (loaded or last saved): the textures changed since are marked.
    MaterialTable savedTable = materialTable;
    UseTable savedUses = materialUses;
    MaterialPresets savedPresets = materialPresets;
    // Undo and redo of the texture settings (Ctrl+Z, Ctrl+Y): the table, the uses and the presets as
    // they were before each edit. Edits in a row (a slider dragged, frame after frame) make one step.
    struct MaterialState {
        MaterialTable table;
        UseTable uses;
        MaterialPresets presets;
    };
    std::vector<MaterialState> undoSteps, redoSteps;
    int lastEditFrame = -10;
    bool editHeld = false; // the mouse button held down without a break since the last edit (one drag)
    auto rememberUndo = [&] {
        const int frame = ImGui::GetFrameCount();
        const bool continuing = frame - lastEditFrame <= 1 || (editHeld && ImGui::IsMouseDown(ImGuiMouseButton_Left));
        editHeld = ImGui::IsMouseDown(ImGuiMouseButton_Left);
        if (!continuing) {
            undoSteps.push_back({materialTable, materialUses, materialPresets});
            if (undoSteps.size() > 100) undoSteps.erase(undoSteps.begin());
            redoSteps.clear();
        }
        lastEditFrame = frame;
    };
    // Textures' settings edited: kept in the table (unless all defaults), their maps made again in
    // place, then the lights and the renderer updated once for all of them (a selection of hundreds
    // stays quick while a slider moves).
    auto applyTextures = [&](const std::vector<std::pair<int, MaterialParams>>& edits) {
        if (edits.empty()) return;
        rememberUndo();
        uint32_t first = ~0u, end = 0;
        for (const auto& [texture, params] : edits) {
            if (material::isDefault(params)) materialTable.erase(texture);
            else materialTable[texture] = params;
            const auto uses = materialUses.find(texture);
            const auto [at, count] = meshScene.applyMaterial(texture, params, uses != materialUses.end() ? &uses->second : nullptr, false);
            if (count) first = std::min(first, at), end = std::max(end, at + count);
        }
        meshScene.buildLights();
        renderer.updateMeshMaterials(meshScene, first < end ? first : 0, first < end ? end - first : 0);
        materialUnsaved = true;
    };
    // The use picked (the mesh group clicked: "model:node", "" when picked from the menu), and whether
    // the edits go to it alone (its own settings over its texture's: only the fields changed there).
    std::string selectedUse, lastPickUse;
    bool useOnly = false;
    auto editingUse = [&] { return useOnly && !selectedUse.empty() && selectedTexture >= 0; };
    // Where the editor's edits go: the texture (and the rest of the selection); its use's own
    // settings (This use only); a linked texture's own settings over its preset's (Linked: the
    // fields it does not override greyed, its preset's); or its preset (Edit the preset).
    enum class EditMode { Texture, Use, Linked, Preset };
    bool presetEdit = false;
    auto editMode = [&] {
        if (editingUse()) return EditMode::Use;
        if (selectedTexture >= 0 && materialPresets.links.count(selectedTexture)) return presetEdit ? EditMode::Preset : EditMode::Linked;
        return EditMode::Texture;
    };
    // The settings something overrides over what it follows (one mechanism for both: a linked texture
    // over its preset, a preset over the one it is built on): what is in its own set is its own, the
    // rest greyed and followed; ticking or unticking a setting moves it in or out of the set.
    static const std::set<std::string> noOwnFields;
    auto ownIn = [](const auto& sets, const auto& key) -> const std::set<std::string>& {
        const auto it = sets.find(key);
        return it != sets.end() ? it->second : noOwnFields;
    };
    // Settings ticked (on) or unticked in an own set (its entry gone when none is left); the Surface
    // settings are never in it (always the texture's own).
    auto toggleIn = [](auto& sets, const auto& key, const std::set<std::string>& fields, bool on) {
        std::set<std::string>& own = sets[key];
        for (const std::string& f : fields) {
            if (material::isSurfaceField(f)) continue;
            if (on) own.insert(f);
            else own.erase(f);
        }
        if (own.empty()) sets.erase(key);
    };
    // A linked texture's own fields (none: empty).
    auto ownOf = [&](int texture) -> const std::set<std::string>& { return ownIn(materialPresets.own, texture); };
    // A preset's own fields over its base (none: empty).
    auto presetOwnOf = [&](const std::string& preset) -> const std::set<std::string>& { return ownIn(materialPresets.baseOwn, preset); };
    // Edit the preset on a preset built on another: its name (else empty), its settings over its base's.
    auto layeredPreset = [&]() -> std::string {
        if (editMode() != EditMode::Preset) return std::string();
        const auto link = materialPresets.links.find(selectedTexture);
        return link != materialPresets.links.end() && materialPresets.bases.count(link->second) ? link->second : std::string();
    };
    // The picked texture's settings as the editor shows them: its texture's, its use's, or its preset's.
    auto shownParams = [&] {
        const MaterialParams texture = materialTable.count(selectedTexture) ? materialTable[selectedTexture] : MaterialParams{};
        if (editMode() == EditMode::Preset)
            return material::withSurfaceOf(materialPresets.presets[materialPresets.links[selectedTexture]], texture);
        if (!editingUse()) return texture;
        const auto t = materialUses.find(selectedTexture);
        const MaterialOverride* own = nullptr;
        if (t != materialUses.end())
            if (auto u = t->second.find(selectedUse); u != t->second.end()) own = &u->second;
        return material::effective(texture, own);
    };
    // An edit of the picked use (before and after, as shown): what changed becomes its own. Returns
    // whether the scene must be rebuilt (the use's first own setting: it gets a material of its own;
    // or its Surface settings); else its maps are made again now.
    auto editUse = [&](const MaterialParams& before, const MaterialParams& after) {
        const std::set<std::string> changed = material::changedFields(before, after);
        if (changed.empty()) return false;
        rememberUndo();
        UseOverrides& uses = materialUses[selectedTexture];
        const bool created = !uses.count(selectedUse);
        MaterialOverride& own = uses[selectedUse];
        material::applyFields(after, changed, own.values);
        own.fields.insert(changed.begin(), changed.end());
        materialUnsaved = true;
        if (created || changed.count("game") || changed.count("traced") || changed.count("opaque")) return true;
        const MaterialParams texture = materialTable.count(selectedTexture) ? materialTable[selectedTexture] : MaterialParams{};
        const auto [first, count] = meshScene.applyMaterial(selectedTexture, texture, &uses);
        renderer.updateMeshMaterials(meshScene, first, count);
        return false;
    };
    // An edit of the picked texture (its settings before and after) made: to it, and to the rest of
    // the selection when it is in it (only what changed). live: their maps made again now (else only
    // kept in the table, the scene being rebuilt).
    // A texture's settings as the table has them (none there: the defaults).
    auto textureParams = [&](int texture) {
        const auto it = materialTable.find(texture);
        return it != materialTable.end() ? it->second : MaterialParams{};
    };
    // The textures linked to a preset, as they come out of it now (only those that change).
    auto followers = [&](const std::string& preset) {
        std::vector<std::pair<int, MaterialParams>> edits;
        for (const auto& [texture, name] : materialPresets.links) {
            if (name != preset) continue;
            const MaterialParams next = material::linked(materialPresets.presets[name], textureParams(texture), ownOf(texture));
            if (!material::changedFields(textureParams(texture), next).empty()) edits.emplace_back(texture, next);
        }
        return edits;
    };
    // A preset changed: the presets built on it made again from it, and the textures linked to any of
    // them follow.
    auto presetChanged = [&](const std::string& preset) {
        material::resolvePresets(materialPresets, preset);
        std::vector<std::pair<int, MaterialParams>> edits = followers(preset);
        for (const std::string& above : material::presetsBuiltOn(materialPresets, preset)) {
            const auto more = followers(above);
            edits.insert(edits.end(), more.begin(), more.end());
        }
        applyTextures(edits);
    };
    // A preset gone (deleted): the presets built on it keep their settings, as their own.
    auto presetGone = [&](const std::string& preset) {
        for (auto it = materialPresets.bases.begin(); it != materialPresets.bases.end();) {
            if (it->second != preset) {
                ++it;
                continue;
            }
            materialPresets.baseOwn.erase(it->first);
            it = materialPresets.bases.erase(it);
        }
        materialPresets.bases.erase(preset);
        materialPresets.baseOwn.erase(preset);
    };
    // Edits of linked textures keep to what is theirs (their own fields, their Surface settings); the
    // rest stays their preset's: only Edit the preset changes a preset.
    auto keepPresets = [&](const std::vector<std::pair<int, MaterialParams>>& edits) {
        std::vector<std::pair<int, MaterialParams>> out;
        for (auto [texture, params] : edits) {
            if (const auto link = materialPresets.links.find(texture); link != materialPresets.links.end())
                params = material::linked(materialPresets.presets[link->second], params, ownOf(texture));
            if (!material::changedFields(textureParams(texture), params).empty()) out.emplace_back(texture, params);
        }
        return out;
    };
    auto editTextures = [&](int picked, const MaterialParams& before, const MaterialParams& after, bool live) {
        std::vector<std::pair<int, MaterialParams>> edits{{picked, after}};
        if (textureSelection.count(picked)) {
            for (int t : textureSelection) {
                if (t == picked) continue;
                const MaterialParams own = textureParams(t);
                MaterialParams next = own;
                material::applyChange(before, after, next);
                if (!material::changedFields(own, next).empty()) edits.emplace_back(t, next);
            }
        }
        rememberUndo();
        edits = keepPresets(edits);
        if (live) return applyTextures(edits);
        for (const auto& [texture, params] : edits) {
            if (material::isDefault(params)) materialTable.erase(texture);
            else materialTable[texture] = params;
        }
        materialUnsaved = true;
    };
    // Textures linked to a preset (they take its settings, keeping their Surface settings; no field
    // of their own yet), or unlinked (name empty: they keep the settings they have, now their own).
    auto linkTextures = [&](const std::set<int>& textures, const std::string& name) {
        rememberUndo();
        std::vector<std::pair<int, MaterialParams>> edits;
        for (int t : textures) {
            materialPresets.own.erase(t);
            if (name.empty()) {
                materialPresets.links.erase(t);
                continue;
            }
            materialPresets.links[t] = name;
            const MaterialParams own = textureParams(t);
            const MaterialParams linked = material::withSurfaceOf(materialPresets.presets[name], own);
            if (!material::changedFields(own, linked).empty()) edits.emplace_back(t, linked);
        }
        applyTextures(edits);
        materialUnsaved = true;
    };
    // An edit of the picked texture's preset (Edit the preset): every texture linked to it follows.
    auto editPreset = [&](const MaterialParams& before, const MaterialParams& after) {
        const auto link = materialPresets.links.find(selectedTexture);
        if (link == materialPresets.links.end()) return;
        std::set<std::string> changed;
        for (const std::string& f : material::changedFields(before, after))
            if (!material::isSurfaceField(f)) changed.insert(f);
        if (changed.empty()) return;
        rememberUndo();
        material::applyFields(after, changed, materialPresets.presets[link->second]);
        presetChanged(link->second);
        materialUnsaved = true;
    };
    // Whether a field takes edits in the editor now: not when it is greyed (Linked: the preset's;
    // This use only: the texture's), until it is ticked as its own.
    auto fieldLive = [&](const std::string& field) {
        switch (editMode()) {
        case EditMode::Use: {
            const auto t = materialUses.find(selectedTexture);
            if (t == materialUses.end()) return false;
            const auto u = t->second.find(selectedUse);
            return u != t->second.end() && u->second.fields.count(field) > 0;
        }
        case EditMode::Linked: return material::isSurfaceField(field) || ownOf(selectedTexture).count(field) > 0;
        case EditMode::Preset: {
            const std::string preset = layeredPreset();
            return preset.empty() || material::isSurfaceField(field) || presetOwnOf(preset).count(field) > 0;
        }
        default: return true;
        }
    };
    // Fields ticked as the picked texture's own (Linked: over its preset's, for every linked texture of
    // the selection; This use only: its use's, over the texture's) or unticked (back to what they
    // follow). Returns whether the scene must be rebuilt (a use gaining or losing all its own settings,
    // or a Surface setting of a use).
    auto toggleOwn = [&](const std::vector<std::string>& names, bool on) {
        if (selectedTexture < 0 || names.empty()) return false;
        const std::set<std::string> fields(names.begin(), names.end());
        if (editMode() == EditMode::Use) {
            const MaterialParams shown = shownParams(); // (ticked: they keep the value they show)
            rememberUndo();
            UseOverrides& uses = materialUses[selectedTexture];
            const bool created = !uses.count(selectedUse);
            MaterialOverride& own = uses[selectedUse];
            if (on) {
                material::applyFields(shown, fields, own.values);
                own.fields.insert(fields.begin(), fields.end());
            } else {
                for (const std::string& f : fields) own.fields.erase(f);
            }
            materialUnsaved = true;
            if (own.fields.empty()) {
                uses.erase(selectedUse);
                if (uses.empty()) materialUses.erase(selectedTexture);
                return true;
            }
            if (created || std::any_of(fields.begin(), fields.end(), material::isSurfaceField)) return true;
            const auto [first, count] = meshScene.applyMaterial(selectedTexture, textureParams(selectedTexture), &uses);
            renderer.updateMeshMaterials(meshScene, first, count);
            return false;
        }
        if (editMode() == EditMode::Preset) {
            // (a preset built on another: its own settings over its base's; unticked, its base's again)
            const std::string preset = layeredPreset();
            if (preset.empty()) return false;
            rememberUndo();
            toggleIn(materialPresets.baseOwn, preset, fields, on);
            presetChanged(preset);
            materialUnsaved = true;
            return false;
        }
        if (editMode() != EditMode::Linked) return false;
        rememberUndo();
        std::set<int> targets = textureSelection;
        targets.insert(selectedTexture);
        std::vector<std::pair<int, MaterialParams>> edits;
        for (int t : targets) {
            const auto link = materialPresets.links.find(t);
            if (link == materialPresets.links.end()) continue;
            toggleIn(materialPresets.own, t, fields, on);
            const MaterialParams next = material::linked(materialPresets.presets[link->second], textureParams(t), ownOf(t));
            if (!material::changedFields(textureParams(t), next).empty()) edits.emplace_back(t, next);
        }
        applyTextures(edits);
        materialUnsaved = true;
        return false;
    };
    // An edit in the editor (the picked texture's settings as shown, before and after), where the mode
    // sends it; the greyed fields' changes dropped. Returns whether the scene must be rebuilt (a
    // Surface setting, or a use gaining its own settings).
    auto commitEdit = [&](const MaterialParams& before, const MaterialParams& after) {
        std::set<std::string> changed;
        for (const std::string& f : material::changedFields(before, after))
            if (fieldLive(f)) changed.insert(f);
        if (changed.empty() || selectedTexture < 0) return false;
        MaterialParams next = before;
        material::applyFields(after, changed, next);
        const bool surface = std::any_of(changed.begin(), changed.end(), material::isSurfaceField);
        switch (editMode()) {
        case EditMode::Use: return editUse(before, next);
        case EditMode::Preset:
            if (surface) {
                // (the Surface settings: the texture's own, not its preset's)
                const MaterialParams own = textureParams(selectedTexture);
                editTextures(selectedTexture, own, material::withSurfaceOf(own, next), false);
                return true;
            }
            editPreset(before, next);
            return false;
        default: editTextures(selectedTexture, before, next, !surface); return surface;
        }
    };
    // The textures of every track and of every racer's models (pod, cockpit, far body), read from
    // the game's files the first time the menu asks for them.
    std::map<int, std::set<int>> modelTextureSets;
    auto texturesOfModels = [&]() -> const std::map<int, std::set<int>>& {
        if (modelTextureSets.empty()) {
            std::vector<int> models;
            for (const swe1r::TrackInfo& t : swe1rTrackTable) models.push_back(t.model);
            for (const swe1r::RacerInfo& r : swe1rRacers)
                for (int m : {r.podModel, r.cockpitModel, r.farModel}) models.push_back(m);
            const uint64_t start = SDL_GetTicksNS();
            modelTextureSets = swe1r::modelTextures(swe1rDir, models);
            std::printf("SWE1R: the textures of %zu models read in %.0f ms\n", modelTextureSets.size(),
                        double(SDL_GetTicksNS() - start) * 1e-6);
        }
        return modelTextureSets;
    };
    auto racerTextures = [&](const swe1r::RacerInfo& r) {
        std::set<int> textures;
        const auto& sets = texturesOfModels();
        for (int m : {r.podModel, r.cockpitModel, r.farModel})
            if (auto it = sets.find(m); it != sets.end()) textures.insert(it->second.begin(), it->second.end());
        return textures;
    };
    if (printTextureSets) {
        std::set<int> pods, tracks;
        for (const swe1r::RacerInfo& r : swe1rRacers) {
            const std::set<int> own = racerTextures(r);
            std::printf("  %-22s %3zu textures\n", r.name.c_str(), own.size());
            pods.insert(own.begin(), own.end());
        }
        const auto& sets = texturesOfModels();
        for (const swe1r::TrackInfo& t : swe1rTrackTable) {
            const auto it = sets.find(t.model);
            const size_t count = it != sets.end() ? it->second.size() : 0;
            // (and the track's scene as a race loads it, its pods left out: what "This track's textures" takes there)
            swe1r::LoadOptions options;
            options.track = &t;
            MeshScene scene;
            std::string error;
            std::set<int> inScene, missing;
            if (swe1r::loadModel(swe1rDir, t.model, options, scene, error))
                for (int texture : scene.materialTextures)
                    if (texture >= 0 && !scene.podTextures.count(texture)) inScene.insert(texture);
            for (int texture : inScene)
                if (it == sets.end() || !it->second.count(texture)) missing.insert(texture);
            std::printf("  %-22s %3zu textures (its scene: %zu, %zu of them not in the model's)\n",
                        swe1r::trackName(t.model) ? swe1r::trackName(t.model) : "?", count, inScene.size(), missing.size());
            std::string numbers;
            if (it != sets.end())
                for (int texture : it->second) numbers += " " + std::to_string(texture);
            std::printf("   %s\n", numbers.c_str());
            if (it != sets.end()) tracks.insert(it->second.begin(), it->second.end());
        }
        std::printf("Every pod's textures: %zu; every track's: %zu\n", pods.size(), tracks.size());
        return 0;
    }
    // A texture picked from the menu: picked before the next frame's menu (pickTexture may remake the
    // preview the menu being built already draws).
    int pickNext = -1;
    // A texture picked to edit (its preview made).
    auto pickTexture = [&](int texture) {
        selectedTexture = texture;
        selectedPreview = {};
        for (size_t m = 0; m < meshScene.materials.size(); ++m) {
            const MeshMaterial& material = meshScene.materials[m];
            if (meshScene.materialTextures[m] != texture || !(material.flags & MeshTextured)) continue;
            selectedPreview = ui.setPreview(0, material.width, material.height, &meshScene.texels[material.texelOffset]);
            break;
        }
    };
    // An eyedropper's colour (RGBA8 sRGB) into the picked texture's settings (or its use's). Returns
    // whether the scene must be rebuilt (see editUse).
    auto setPickedColour = [&](int which, uint32_t texel) {
        if (selectedTexture < 0) return false;
        const MaterialParams before = shownParams();
        MaterialParams p = before;
        float rgb[3];
        for (int k = 0; k < 3; ++k) rgb[k] = material::srgbToLinear(float((texel >> (8 * k)) & 255u) / 255.0f);
        if (which == 5) {
            std::copy_n(rgb, 3, p.emissiveTint);
            p.emissiveUseTint = true;
        } else {
            MaskParams* masks[4] = {&p.roughness, &p.metallic, &p.emissive, &p.height};
            MaskParams& m = *masks[std::clamp(which, 1, 4) - 1];
            std::copy_n(rgb, 3, m.key);
            m.useKey = true;
        }
        return commitEdit(before, p);
    };
    // The heat haze's sources: each engine's fire (textures 116, 117) and exhaust smoke (118, or
    // the live pods' own), as its group and its box in that group's frame.
    struct HeatSource {
        uint32_t group, material;
        float lo[3], hi[3];
    };
    std::vector<HeatSource> heatSources;
    auto findHeatSources = [&] {
        heatSources.clear();
        // Triangles of one quad share vertices: one source per connected set.
        std::map<uint32_t, uint32_t> parent;
        auto root = [&](uint32_t v) {
            while (parent[v] != v) v = parent[v] = parent[parent[v]];
            return v;
        };
        std::vector<uint32_t> exhaust;
        for (uint32_t t = 0; t < meshScene.triangleCount(); ++t) {
            const int texture = meshScene.materialTextures[meshScene.triangleMaterials[t]];
            // (the exhausts' smoke, behind the engines; not the fire inside them, 116 and 117: the haze
            // would ripple over the engines themselves)
            if (texture != swe1r::PodExhaustTexture && texture != 118) continue;
            exhaust.push_back(t);
            for (int k = 0; k < 3; ++k) parent.try_emplace(meshScene.indices[t * 3 + uint32_t(k)], meshScene.indices[t * 3 + uint32_t(k)]);
            const uint32_t r0 = root(meshScene.indices[t * 3]);
            for (int k = 1; k < 3; ++k) parent[root(meshScene.indices[t * 3 + uint32_t(k)])] = r0;
        }
        std::map<uint32_t, size_t> byRoot;
        for (uint32_t t : exhaust) {
            const uint32_t r = root(meshScene.indices[t * 3]);
            auto [it, fresh] = byRoot.try_emplace(r, heatSources.size());
            if (fresh) heatSources.push_back({meshScene.groupOf(t), meshScene.triangleMaterials[t], {1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}});
            HeatSource& h = heatSources[it->second];
            for (int k = 0; k < 3; ++k) {
                const float* p = meshScene.vertices[meshScene.indices[t * 3 + uint32_t(k)]].position;
                for (int c = 0; c < 3; ++c) h.lo[c] = std::min(h.lo[c], p[c]), h.hi[c] = std::max(h.hi[c], p[c]);
            }
        }
    };
    // Loading a scene: its options from the current state (here), the parse (swe1r::loadModel, on
    // copies only, so it can run on another thread), then the result applied (here).
    struct SceneLoad {
        int model = -1;
        uint64_t generation = 0; // loadGeneration when started: a later load makes it stale
        uint64_t start = 0;
        bool ok = false;
        std::string error;
        MeshScene scene;
        PreparedScene prepared; // (what the renderer makes of it on the CPU: done with the load, in the background)
        std::set<std::pair<int, uint32_t>> effects;
    };
    uint64_t loadGeneration = 0;
    auto loadOptions = [&](int model) {
        // A track's look first: its light streaks are made with the scene.
        if (model >= 0 && model != lookModel) {
            lookModel = model;
            applyLook(model);
            lookFreshlyApplied = true;
        }
        swe1r::LoadOptions options;
        options.lightStreaks = streakLook;
        options.allLightStreaks = allLightStreaks;
        options.track = swe1r::findTrack(swe1rTrackTable, model);
        options.pod = swe1rPod >= 0 && swe1rPod < int(swe1rRacers.size()) ? &swe1rRacers[size_t(swe1rPod)] : nullptr;
        for (int podModel : livePodModels) {
            const swe1r::RacerInfo* racer = nullptr;
            for (const swe1r::RacerInfo& r : swe1rRacers)
                if (r.podModel == podModel) racer = &r;
            options.livePods.push_back(racer);
        }
        if (!livePodModels.empty()) options.pod = nullptr; // the game's own pods instead
        if (detailedRacers) options.assembledPods = options.livePods; // (each whole, for while the game shows its far body)
        if (drawGameModels)
            for (const auto& [key, copies] : genericGroups) options.generic.push_back({key.first, key.second, copies});
        options.traceBinder = traceBinder;
        // The game's pods, through the same list (exactly what the game draws, its detail and its
        // cockpits) when its models are drawn that way; else built from their parts.
        if (drawGameModels && !genericGroups.empty()) options.livePods.clear();
        options.center[1] = 1.0f;
        return options;
    };
    auto parseScene = [omm = gpu.omm](std::string dir, int model, swe1r::LoadOptions options, MaterialTable glowing, UseTable uses,
                         uint64_t generation, uint64_t start) {
        SceneLoad load;
        load.model = model;
        load.generation = generation;
        load.start = start;
        options.effectGroups = &load.effects;
        options.glowing = &glowing;
        options.uses = &uses;
        load.ok = swe1r::loadModel(dir, model, options, load.scene, load.error);
        if (load.ok) {
            load.scene.applyMaterials(glowing, uses);
            load.prepared = Renderer::prepareScene(load.scene, omm);
        }
        return load;
    };
    auto applyScene = [&](SceneLoad& load) {
        const int model = load.model;
        if (!load.ok) {
            std::printf("SWE1R: model %d: %s\n", model, load.error.c_str());
            return false;
        }
        MeshScene& scene = load.scene;
        const auto& effects = load.effects;
        const uint64_t loadStart = load.start;
        // The same track again (the game drew something new, a setting changed): its animation
        // goes on from where it is, so its moving parts do not jump.
        const bool sameTrack = model == swe1rModel && scene.animatedNodes.size() == meshScene.animatedNodes.size();
        genericLoaded.clear();
        for (const MeshPlacedGroup& g : scene.placedGroups)
            if (g.genericModel >= 0) genericLoaded.insert(g.genericModel);
        std::vector<Swe1rBridgeGroup> kept;
        for (const auto& [m, node] : effects) kept.push_back({m, node});
        gameLink.setKeptGroups(kept);
        if (!effects.empty()) std::printf("SWE1R: %zu of the game's mesh groups are effects, left to it\n", effects.size());
        // (how long each step holds up this thread: logged with the load)
        const uint64_t applyStart = SDL_GetTicksNS();
        // (the same scene again, the game's models changed or a setting: the picture's history kept)
        renderer.setMeshScene(scene, model == swe1rModel && (model >= 0 || menuScene), &load.prepared);
        const uint64_t uploaded = SDL_GetTicksNS();
        swe1rModel = model;
        menuScene = model == swe1r::NoTrack;
        std::copy(std::begin(scene.boundsMin), std::end(scene.boundsMin), meshMin);
        std::copy(std::begin(scene.boundsMax), std::end(scene.boundsMax), meshMax);
        const char* name = swe1r::trackName(model);
        uint32_t nonOpaque = 0;
        for (const MeshGroup& group : scene.groups) nonOpaque += group.nonOpaqueTriangles;
        std::printf("SWE1R: model %d%s%s: %u triangles (%u alpha-tested), %zu moving parts, %zu scrolling textures, "
                    "sky dome %u triangles, %zu materials, %.1f MB of texels, %.0f x %.0f x %.0f units "
                    "(loaded in %.0f ms, game frame %u)\n",
                    model, name ? " " : "", name ? name : "", scene.triangleCount(), nonOpaque,
                    scene.animatedNodes.size(), scene.uvTracks.size(), scene.skyDomeTriangles, scene.materials.size(),
                    scene.texels.size() * 4.0 / (1024.0 * 1024.0), meshMax[0] - meshMin[0], meshMax[1] - meshMin[1],
                    meshMax[2] - meshMin[2], double(SDL_GetTicksNS() - loadStart) * 1e-6,
                    gameLink.live() ? gameLink.state().frame : 0u);
        std::printf("SWE1R: %zu glowing triangles (light list)\n", scene.lightTriangles.size());
        if (scene.skyWidth > 0) {
            std::printf("SWE1R: its sky is brightest towards (%.2f, %.2f, %.2f), %.2fx its average\n",
                        scene.skyBrightest[0], scene.skyBrightest[1], scene.skyBrightest[2], scene.skyBrightestContrast);
        }
        const uint64_t moveStart = SDL_GetTicksNS();
        meshScene = std::move(scene);
        fireGlow.clear(); // (another scene: its materials' glow as they are now)
        const uint64_t moved = SDL_GetTicksNS();
        flareOccluder.build(meshScene, swe1r::LightStreakTexture);
        const uint64_t occluded = SDL_GetTicksNS();
        findHeatSources();
        const uint64_t heated = SDL_GetTicksNS();
        if (!heatSources.empty() || !meshScene.heatSegments.empty())
            std::printf("SWE1R: %zu engine exhausts (heat haze)\n", heatSources.size() + meshScene.heatSegments.size());
        // The texture picked stays picked when the same track loads again (an undo, the game's changes);
        // its preview made again from the new scene.
        if (!sameTrack) selectedTexture = -1;
        else if (selectedTexture >= 0) pickNext = selectedTexture;
        const swe1r::TrackInfo* track = swe1r::findTrack(swe1rTrackTable, model);
        swe1rSuns = track ? swe1r::gameSuns(track->planet, track->planetTrackNumber) : std::vector<swe1r::GameSun>{};
        if (!swe1rSuns.empty()) {
            const float* d = swe1rSuns[0].direction;
            std::printf("SWE1R: the game's sun towards (%.0f, %.0f, %.0f), %zu sun(s)\n", d[0], d[1], d[2], swe1rSuns.size());
        }
        if (!sameTrack) {
            meshAnimTime = 0.0f;
            gameNodes.clear();
        }
        meshScene.animate(meshAnimTime, meshTransforms, gameNodes.empty() ? nullptr : &gameNodes);
        const uint64_t done = SDL_GetTicksNS();
        auto ms = [](uint64_t a, uint64_t b) { return double(b - a) * 1e-6; };
        std::printf("SWE1R: applied in %.1f ms (renderer %.1f, scene swap %.1f, flare occluder %.1f, heat haze %.1f, animation %.1f)\n",
                    ms(applyStart, done) - ms(uploaded, moveStart), ms(applyStart, uploaded), ms(moveStart, moved), ms(moved, occluded),
                    ms(occluded, heated), ms(heated, done));
        return true;
    };
    // At once (startup, the menu's actions): whatever loads in the background is out of date then.
    auto loadSwe1r = [&](int model) {
        SceneLoad load = parseScene(swe1rDir, model, loadOptions(model), materialTable, materialUses, ++loadGeneration, SDL_GetTicksNS());
        return applyScene(load);
    };
    // The look as saved (the menu's Revert): the track again when its light streaks change.
    // The light streaks' look changed from before: the track rebuilt with them.
    auto rebuildIfStreaksChanged = [&](const swe1r::LightStreakLook& before) {
        const bool same = before.sprite == streakLook.sprite && before.sprite2 == streakLook.sprite2 &&
                          before.radius == streakLook.radius && before.customColor == streakLook.customColor &&
                          std::equal(std::begin(before.color), std::end(before.color), std::begin(streakLook.color));
        if (!same && (swe1rModel >= 0 || menuScene)) loadSwe1r(menuScene ? swe1r::NoTrack : swe1rModel);
        streakEdited = false;
    };
    auto revertLook = [&] {
        const swe1r::LightStreakLook before = streakLook;
        applyLook(swe1rModel);
        rebuildIfStreaksChanged(before);
    };
    // A look copied (Looks tab) to paste onto another track, and where it came from.
    std::optional<swe1r::LookFile::Section> copiedLook;
    std::string copiedLookFrom;
    // In the background (the game drew something new): the scene there now keeps being drawn
    // until the new one is ready (pollSceneLoad), so following the game never stalls on a parse.
    std::future<SceneLoad> pendingLoad;
    bool reloadAgain = false; // asked again while one was loading: once it is done
    auto reloadInBackground = [&] {
        if (pendingLoad.valid()) {
            reloadAgain = true;
            return;
        }
        pendingLoad = std::async(std::launch::async, parseScene, swe1rDir, swe1rModel, loadOptions(swe1rModel), materialTable, materialUses,
                                 loadGeneration, SDL_GetTicksNS());
    };
    auto pollSceneLoad = [&] {
        if (!pendingLoad.valid() || pendingLoad.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        SceneLoad load = pendingLoad.get();
        if (load.generation == loadGeneration && load.model == swe1rModel) applyScene(load);
        if (reloadAgain) {
            reloadAgain = false;
            reloadInBackground();
        }
    };
    // The track's texture under a ray (brute force: picking only runs with the menu open).
    // The nearest point of the scene along a ray, and its triangle's normal facing the ray; false: nothing.
    auto pickMeshPoint = [&](Vec3 origin, Vec3 dir, Vec3& point, Vec3& normal) {
        float best = 1e30f;
        const auto& v = meshScene.vertices;
        uint32_t group = 0;
        for (uint32_t t = 0; t < meshScene.triangleCount(); ++t) {
            while (group + 1 < meshScene.groups.size() && t >= meshScene.groups[group + 1].firstTriangle) ++group;
            std::array<float, 3> placed[3];
            for (int k = 0; k < 3; ++k) {
                const float* p = v[meshScene.indices[t * 3 + uint32_t(k)]].position;
                placed[k] = group > 0 && group < meshTransforms.size() ? MeshScene::place(meshTransforms[group], p)
                                                                       : std::array<float, 3>{p[0], p[1], p[2]};
            }
            const float* a = placed[0].data();
            const float* b = placed[1].data();
            const float* c = placed[2].data();
            Vec3 e1{b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2{c[0] - a[0], c[1] - a[1], c[2] - a[2]};
            Vec3 pv = cross(dir, e2);
            float det = dot(e1, pv);
            if (std::fabs(det) < 1e-9f) continue;
            Vec3 sv{origin.x - a[0], origin.y - a[1], origin.z - a[2]};
            float u = dot(sv, pv) / det;
            if (u < 0.0f || u > 1.0f) continue;
            Vec3 q = cross(sv, e1);
            float w = dot(dir, q) / det;
            if (w < 0.0f || u + w > 1.0f) continue;
            float distance = dot(e2, q) / det;
            if (distance <= 0.0f || distance >= best) continue;
            best = distance;
            normal = normalize(cross(e1, e2));
        }
        if (best >= 1e30f) return false;
        if (dot(normal, dir) > 0.0f) normal = Vec3{-normal.x, -normal.y, -normal.z};
        point = Vec3{origin.x + dir.x * best, origin.y + dir.y * best, origin.z + dir.z * best};
        return true;
    };
    auto pickMeshTexture = [&](Vec3 origin, Vec3 dir) {
        float best = 1e30f;
        int texture = -1;
        const auto& v = meshScene.vertices;
        uint32_t group = 0;
        for (uint32_t t = 0; t < meshScene.triangleCount(); ++t) {
            while (group + 1 < meshScene.groups.size() && t >= meshScene.groups[group + 1].firstTriangle) ++group;
            std::array<float, 3> placed[3];
            for (int k = 0; k < 3; ++k) {
                const float* p = v[meshScene.indices[t * 3 + uint32_t(k)]].position;
                placed[k] = group > 0 && group < meshTransforms.size() ? MeshScene::place(meshTransforms[group], p)
                                                                       : std::array<float, 3>{p[0], p[1], p[2]};
            }
            const float* a = placed[0].data();
            const float* b = placed[1].data();
            const float* c = placed[2].data();
            Vec3 e1{b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2{c[0] - a[0], c[1] - a[1], c[2] - a[2]};
            Vec3 p = cross(dir, e2);
            float det = dot(e1, p);
            if (std::fabs(det) < 1e-9f) continue;
            Vec3 s{origin.x - a[0], origin.y - a[1], origin.z - a[2]};
            float u = dot(s, p) / det;
            if (u < 0.0f || u > 1.0f) continue;
            Vec3 q = cross(s, e1);
            float w = dot(dir, q) / det;
            if (w < 0.0f || u + w > 1.0f) continue;
            float distance = dot(e2, q) / det;
            if (distance <= 0.0f || distance >= best) continue;
            best = distance;
            uint32_t material = meshScene.triangleMaterials[t];
            lastPickUse = t < meshScene.triangleUses.size() && meshScene.triangleUses[t] < meshScene.useNames.size()
                              ? meshScene.useNames[meshScene.triangleUses[t]]
                              : std::string();
            texture = material < meshScene.materialTextures.size() ? meshScene.materialTextures[material] : -1;
            // Its texel there (nearest), wrapped like the path tracer's.
            const MeshMaterial& mm = meshScene.materials[material];
            if ((mm.flags & MeshTextured) && mm.width && mm.height) {
                const MeshVertex& va = v[meshScene.indices[t * 3]];
                const MeshVertex& vb = v[meshScene.indices[t * 3 + 1]];
                const MeshVertex& vc = v[meshScene.indices[t * 3 + 2]];
                const float tu = va.uv[0] * (1.0f - u - w) + vb.uv[0] * u + vc.uv[0] * w + mm.uvOffset[0];
                const float tv = va.uv[1] * (1.0f - u - w) + vb.uv[1] * u + vc.uv[1] * w + mm.uvOffset[1];
                auto wrap = [](int i, int n, bool mirror, bool clamp) {
                    if (clamp) return std::clamp(i, 0, n - 1);
                    if (!mirror) return ((i % n) + n) % n;
                    const int k = ((i % (2 * n)) + 2 * n) % (2 * n);
                    return k < n ? k : 2 * n - 1 - k;
                };
                const int x = wrap(int(std::floor(tu * float(mm.width))), int(mm.width), (mm.flags & MeshMirrorU) != 0,
                                   (mm.flags & MeshClampU) != 0);
                const int y = wrap(int(std::floor(tv * float(mm.height))), int(mm.height), (mm.flags & MeshMirrorV) != 0,
                                   (mm.flags & MeshClampV) != 0);
                pickedTexel = meshScene.texels[mm.texelOffset + size_t(y) * mm.width + size_t(x)];
            }
        }
        return texture;
    };
    if (swe1rModel >= 0 && !loadSwe1r(swe1rModel)) swe1rModel = -1;
    if (viewModel >= 0 && swe1rModel < 0) {
        // A model alone: every mesh group of it, each at rest (its node's own frame).
        viewModelRest = swe1r::meshGroupRestPlaces(swe1rDir, viewModel);
        for (const auto& [node, place] : viewModelRest) genericGroups[{viewModel, node}] = 1;
        genericWhole.insert(viewModel);
        if (loadSwe1r(swe1r::NoTrack)) std::printf("SWE1R: model %d alone, %zu mesh groups\n", viewModel, genericGroups.size());
    }
    std::vector<int> swe1rTracks; // listed for the menu the first time it is opened

    std::printf("%s\n", systemInfo(gpu.physicalDevice).c_str());
    std::printf("Display: Windows HDR %s, paper white %.0f nits, peak %.0f nits\n",
                displayHdr.enabled ? "on" : "off", displayHdr.paperWhiteNits, displayHdr.peakNits);
    std::printf("Output: %s\n", outputName(gpu.hdrActive));
    std::printf("Controls: WASD fly, E/Q up/down, Shift x2, Ctrl /2, the wheel sets the speed, the mouse looks, a controller too;\n"
                "          M menu (the left Alt held: its Keys tab), P camera, I picture, F stats,\n"
                "          T tags the view (tags\\tags.txt), Esc quit (in the game: Alt + these keys)\n");

    // The game's camera while it races (through the EP1ReTraced probe), else free fly.
    enum class CameraMode { Free, Game };
    CameraMode cameraMode = CameraMode::Free;
    PerspectiveCamera flyCamera;
    bool recordPending = false; // inside the game: started once its frames come
    bool recordBoth = false;    // this recording: the game's own picture too (recorderOriginal)
    bool originalPending = false; // recorderOriginal: started with the first frame of its kind
    float flySpeed = 30.0f; // scene units per second; the mouse wheel changes it, Shift doubles it, Ctrl halves it
    bool mouseLook = false; // free fly with the menu closed: the mouse is captured and looks around
    int mouseLookSettle = 0;
    bool rightLook = false; // free fly with the menu open: the right button held (pressed on the scene) looks around
    const char* cameraModeNames[] = {"free fly", "the game's"};
    // What a picture keeps to find its view again (Renderer::saveScreenshot's texts, --from-picture): how to
    // reproduce it (track, pod, camera, time of day), what was going on, the look and the settings file.
    auto pictureTexts = [&]() {
        std::vector<std::pair<std::string, std::string>> texts;
        const Vec3 e = flyCamera.eye, f = flyCamera.forward(), u = flyCamera.up();
        char repro[640];
        std::snprintf(repro, sizeof(repro),
                      "--swe1r %d --swe1r-pod %d --eye %.4f %.4f %.4f --look %.4f %.4f %.4f --up %.4f %.4f %.4f --fov %.3f --time %.3f --size %ux%u",
                      swe1rModel, swe1rPod, e.x, e.y, e.z, e.x + f.x, e.y + f.y, e.z + f.z, u.x, u.y, u.z, flyCamera.fovDeg, timeOfDay,
                      renderer.displayedImage().extent.width, renderer.displayedImage().extent.height);
        texts.push_back({"EP1ReTraced repro", repro});
        std::string state;
        auto line = [&](const char* key, const std::string& value) { state += std::string(key) + ": " + value + "\n"; };
        line("track", (swe1rModel >= 0 && swe1r::trackName(swe1rModel) ? std::string(swe1r::trackName(swe1rModel)) : std::string("none")) +
                             " (model " + std::to_string(swe1rModel) + ")");
        line("camera", cameraModeNames[int(cameraMode)]);
        line("inside the game", pictureOut ? "yes" : "no");
        if (gameLink.live()) {
            const Swe1rBridge& g = gameLink.state();
            line("game", std::string(g.racing ? "racing" : "not racing") + ", planet " + std::to_string(g.planet) + " track " +
                               std::to_string(g.planetTrackNumber) + ", frame " + std::to_string(g.frame));
        }
        if (replaying) line("replay frame", std::to_string(replay.frame(replay.index()).index));
        if (pictureOut && pictureLink.block() && pictureLink.block()->sessionCapture)
            line("session capture", "running, " + std::to_string(pictureLink.block()->sessionCaptureSeconds) + " s in");
        line("material view", std::to_string(materialView));
        char when[64];
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_s(&local, &now);
        std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &local);
        line("taken", when);
        texts.push_back({"EP1ReTraced state", state});
        std::string lookText;
        for (const auto& [key, value] : captureLook()) lookText += key + "=" + value + "\n";
        texts.push_back({"EP1ReTraced look", lookText});
        std::ifstream settingsFile(clientSettings.path(), std::ios::binary);
        const std::string settingsText{std::istreambuf_iterator<char>(settingsFile), std::istreambuf_iterator<char>()};
        texts.push_back({"EP1ReTraced settings", std::string("section: ") + (gameHosted ? "in the game" : "standalone") + "\n" + settingsText});
        return texts;
    };
    PerspectiveCamera lastFly; // where the free fly camera was when last left
    bool hasLastFly = false;
    auto setCamera = [&](CameraMode mode) {
        if (cameraMode == CameraMode::Free && mode != CameraMode::Free) lastFly = flyCamera, hasLastFly = true;
        if (mode != cameraMode) renderer.resetHistory();
        if (cameraMode == CameraMode::Game && mode != CameraMode::Game && flyCamera.fixedBasis) {
            flyCamera.lookAt(flyCamera.eye, flyCamera.eye + flyCamera.fixedForward); // free from there
        }
        cameraMode = mode;
        std::printf("Camera: %s\n", cameraModeNames[int(cameraMode)]);
    };
    auto cycleCamera = [&] {
        // During the game's race: its camera or free fly (to look about while it goes on).
        if (gameLink.live() && gameLink.state().racing && swe1rModel >= 0)
            setCamera(cameraMode == CameraMode::Game ? CameraMode::Free : CameraMode::Game);
    };
    if (hasEye) flyCamera.lookAt({startEye[0], startEye[1], startEye[2]}, {startLook[0], startLook[1], startLook[2]});
    if (startFov > 0.0f) flyCamera.fovDeg = std::clamp(startFov, 5.0f, 170.0f);
    if (!pictureLook.empty()) pictureLookModel = swe1rModel;
    if (hasEye && hasUp) {
        // (its roll: the game's camera leans in turns)
        flyCamera.fixedBasis = true;
        flyCamera.fixedForward = normalize(Vec3{startLook[0] - startEye[0], startLook[1] - startEye[1], startLook[2] - startEye[2]});
        flyCamera.fixedUp = normalize(Vec3{startUp[0], startUp[1], startUp[2]});
    }
    Movie movie; // a whole video in one run (the control channel's "movie", movie/movie.py)
    // Recording (R on its own, Alt+R in the game): what is recorded, as it is now.
    auto recordSource = [&]() {
        Recorder::Source source;
        if (!pictureOut) { // (inside the game: its frames as they come, below)
            const Image& frame = renderer.hudlessImage();
            source.image = frame.image;
            source.extent = frame.extent;
            source.mode = gpu.hdrActive ? 1 : 0;
            source.paperWhite = displayHdr.paperWhiteNits;
            source.peakNits = displayHdr.peakNits;
        }
        return source;
    };
    // A camera flight written frame by frame for a video (the control channel's "film", movie/movie.py): the
    // camera through its points, each frame exactly one of the video's, its pixels (4 bytes each: R8G8B8A8, in
    // HDR R10G10B10A2, PQ) into a file or a pipe, once `preroll` frames have settled at the first point.
    struct Film {
        FILE* file = nullptr;
        std::vector<std::array<float, 7>> points; // eye, look at, field of view
        int frame = 0, count = 0;                 // (frame: below 0 while settling)
        float fps = 60.0f;
        bool replayed = false; // a recording's photo mode flight instead ("filmreplay"), from `start` (its seconds)
        double start = 0.0, speed = 1.0, smooth = 0.0;
        double time() const { return start + double(std::max(frame, 0)) / fps * speed; }
        std::array<float, 7> at(float t) const { // t 0..1 (Catmull-Rom, the points evenly apart in time)
            const int n = int(points.size());
            const float x = std::clamp(t, 0.0f, 1.0f) * float(n - 1);
            const int i = std::min(int(x), std::max(n - 2, 0));
            const float u = x - float(i);
            auto p = [&](int k, size_t c) {
                if (k < 0) return n > 1 ? 2.0f * points[0][c] - points[1][c] : points[0][c];
                if (k >= n) return n > 1 ? 2.0f * points[size_t(n - 1)][c] - points[size_t(n - 2)][c] : points[0][c];
                return points[size_t(k)][c];
            };
            std::array<float, 7> out{};
            for (size_t c = 0; c < 7; ++c) {
                const float a = p(i - 1, c), b = p(i, c), d = p(i + 1, c), e = p(i + 2, c);
                out[c] = 0.5f * (2.0f * b + (d - a) * u + (2.0f * a - 5.0f * b + 4.0f * d - e) * u * u + (3.0f * b - a - 3.0f * d + e) * u * u * u);
            }
            return out;
        }
    } film;
    // A flight kept (L, on its own): the camera's way over a track, picture by picture, into flights\ next to the
    // exe, to be rendered again for a video (movie/movie.py). Text: "track", "pod", "time" (of day), "lamp", then a
    // line each "at" <seconds> <eye> <forward> <vertical angle, degrees>, in EP1ReTraced's scene.
    struct Flight {
        std::ofstream file;
        std::string path;
        double seconds = 0.0;
        int track = -1, pod = -1;
    } flight;
    auto toggleFlight = [&] {
        if (flight.file.is_open()) {
            flight.file.close();
            std::printf("Flight: %.1f s kept in %s\n", flight.seconds, flight.path.c_str());
            return;
        }
        if (pictureOut || replaying || swe1rModel < 0 || menuScene) return;
        const char* base = SDL_GetBasePath();
        const std::filesystem::path dir = std::filesystem::path(base ? base : ".") / "flights";
        std::error_code ignored;
        std::filesystem::create_directories(dir, ignored);
        char name[64];
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        localtime_s(&local, &now);
        std::strftime(name, sizeof(name), "%Y%m%d-%H%M%S", &local);
        std::filesystem::path file = dir / (std::string(name) + ".flight");
        for (int n = 2; std::filesystem::exists(file) && n < 1000; ++n) file = dir / (std::string(name) + "_" + std::to_string(n) + ".flight");
        flight = Flight{};
        flight.path = file.string();
        flight.track = swe1rModel;
        flight.pod = swe1rPod;
        flight.file.open(file);
        if (!flight.file) {
            std::printf("Flight: cannot write %s\n", flight.path.c_str());
            return;
        }
        flight.file << "track " << swe1rModel << "\npod " << swe1rPod << "\ntime " << timeOfDay << "\nlamp " << int(lampWanted) << "\n";
        std::printf("Flight: into %s\n", flight.path.c_str());
    };
    // The headlights on or off, by the player: the other way than they are now.
    std::string bannerText; // (said at the top of the screen, until then)
    uint64_t bannerUntil = 0;
    auto toggleLamp = [&] {
        if (swe1rModel < 0 || menuScene) return;
        lampWanted = !lampWanted;
        bannerUntil = 0;
    };
    // O / P in the game: the comparison wiped one way to the game's own picture (0) or EP1ReTraced's (100),
    // and left there; U to half and half (50).
    auto wipeToward = [&](float share) {
        if (std::fabs(pathTracedShare - share) < 0.01f && !wiping) return;
        wipeFrom = pathTracedShare;
        wipeTo = share;
        wipeStart = double(SDL_GetTicksNS()) * 1e-9;
        wiping = true;
    };
    auto toggleRecording = [&] {
        if (recorder.recording() || recordPending) {
            recorder.stop();
            recorderOriginal.stop();
            recordPending = originalPending = false;
            return;
        }
        if (!recorderReady) return;
        recordBoth = recordSettings.withOriginal && recorderOriginalReady;
        if (pictureOut) {
            // (the game's frames come once asked for: started with the first one)
            recordPending = true;
            return;
        }
        // On its own: the second file from the classic picture, its first frame with the first frame drawn for it.
        originalPending = recorder.start(recordSettings, recordSource(), recordAudioPid) && recordBoth;
    };
    // The classic picture as the second recording takes it (where the game's own is not to be had).
    auto classicSource = [&](int mode) {
        Recorder::Source source;
        const Image& frame = renderer.classicImage();
        source.image = frame.image;
        source.extent = frame.extent;
        source.mode = mode;
        source.paperWhite = displayHdr.paperWhiteNits;
        source.peakNits = displayHdr.peakNits;
        return source;
    };
    // The second file started (beside the first, <name>_original.mp4) with source.
    auto startOriginal = [&](const Recorder::Source& source, uint32_t process) {
        originalPending = false;
        std::filesystem::path original = recorder.path();
        original.replace_filename(original.stem().u8string() + u8"_original.mp4");
        if (!recorderOriginal.start(recordSettings, source, process, original)) recordBoth = false; // (its message says why)
    };
    // A track loaded: overlook it from above one corner, in free fly.
    auto overlookMesh = [&] {
        Vec3 centre{(meshMin[0] + meshMax[0]) * 0.5f, (meshMin[1] + meshMax[1]) * 0.5f, (meshMin[2] + meshMax[2]) * 0.5f};
        float size = std::max(meshMax[0] - meshMin[0], meshMax[2] - meshMin[2]);
        if (cameraMode != CameraMode::Free) setCamera(CameraMode::Free);
        flyCamera.lookAt(centre + Vec3{-0.35f * size, 0.3f * size, -0.45f * size}, centre);
        renderer.resetHistory();
    };
    auto viewStart = [&] {
        if (!meshScene.hasStartView) return;
        if (cameraMode != CameraMode::Free) setCamera(CameraMode::Free);
        const float* e = meshScene.startEye;
        const float* t = meshScene.startTarget;
        flyCamera.lookAt(Vec3{e[0], e[1], e[2]}, Vec3{t[0], t[1], t[2]});
        std::printf("SWE1R: start view --eye %.2f %.2f %.2f --look %.2f %.2f %.2f\n", e[0], e[1], e[2], t[0], t[1], t[2]);
        renderer.resetHistory();
    };
    if (swe1rModel >= 0 && !hasEye) {
        if (swe1rViewStart) viewStart();
        else overlookMesh();
    }
    FrameConstants previous{};
    uint64_t totalFrames = 0;
    ControlServer control;
    constexpr int DefaultControlPort = 47801; // (tools/ep1retraced_control.py's)
    // The channel writes files (pictures, movies) anywhere only for the tool that started this EP1ReTraced with --control;
    // when it was opened from the menu, only pictures, into the user's temporary folder.
    const bool toolStarted = controlPort > 0;
    auto mayWritePicture = [&](const std::string& path) {
        if (toolStarted) return true;
        std::error_code error;
        const std::filesystem::path base = std::filesystem::weakly_canonical(std::filesystem::temp_directory_path(error), error);
        const std::filesystem::path at = std::filesystem::weakly_canonical(std::filesystem::path(path), error);
        if (error || base.empty() || at.extension() != ".png") return false;
        return std::mismatch(base.begin(), base.end(), at.begin(), at.end()).first == base.end();
    };
    if (controlPort <= 0 && controlChannel) controlPort = DefaultControlPort;
    if (controlPort > 0 && !control.start(uint16_t(controlPort))) std::printf("Control: could not listen on port %d\n", controlPort);
    double gpuMsSum[Renderer::TimerCount] = {}; // (the GPU timings, summed for their average at exit)
    uint64_t gpuMsFrames = 0;
    uint32_t accumulatedFrames = 0;
    uint32_t maxBounces = std::clamp(startBounces, 1u, 16u);
    bool denoise = startDenoised;
    int reliefQuality = std::clamp(startRelief, 0, 3), parallaxSteps = std::clamp(startParallaxSteps, 4, 32);
    bool restoreRayReconstruction = false; // N turned RR off; N again turns it back on
    float animationTime = 0.0f; // the shaders' clock (heat haze ripples)
    float windDrift[2] = {0.0f, 0.0f}; // accumulated cloud drift (x, z)
    bool needsResize = false;
    // Inside the game: its frames as it shows them (before EP1ReTraced's overlay), the newest one, for the
    // recordings and, EP1ReTraced showing them, to be shown. Recording both: EP1ReTraced's frames (kind 0) and
    // the game's own (kind 1, recorderOriginal).
    auto serveGameFrames = [&]() {
        // (the game's own picture the second file's only with its camera: else the classic one, EP1ReTraced's)
        pictureLink.setCaptureWanted(recorder.recording() || recordPending, recordBoth && gamePicture);
        Recorder::Source game[2];
        int64_t gameUs[2] = {};
        VkImage gameUnder = VK_NULL_HANDLE; // EP1ReTraced's picture the frame shown was drawn over
        for (int kind = 0; kind < (recordBoth && gamePicture ? 2 : 1); ++kind) {
            const swe1r::PictureLink::Captured captured = pictureLink.takeCapture(kind);
            game[kind].image = captured.image;
            game[kind].extent = captured.extent;
            game[kind].mode = captured.hdr ? 2 : 0;
            game[kind].paperWhite = captured.paperWhite;
            game[kind].peakNits = captured.peakNits;
            game[kind].external = true;
            gameUs[kind] = captured.timeUs;
            if (kind == 0) gameUnder = captured.under;
        }
        if (recordBoth && !gamePicture && classicRecorded && game[0].image) {
            game[1] = classicSource(game[0].mode);
            gameUs[1] = gameUs[0];
        }
        // Each started with the first frame of its kind (the game draws both in each frame; not in step
        // it draws the kinds in turn, and the second file then starts a game frame after the first).
        const uint32_t process = pictureLink.block() ? pictureLink.block()->gameProcess : 0;
        if (recordPending && game[0].image) {
            recordPending = false;
            originalPending = recorder.start(recordSettings, game[0], process) && recordBoth;
        }
        if (originalPending && !recorder.recording()) originalPending = false; // (the first already stopped)
        if (originalPending && game[1].image) startOriginal(game[1], process);
        if (recorder.recording() && game[0].image) recorder.frame(game[0], gameUs[0]);
        if (recorderOriginal.recording() && game[1].image) recorderOriginal.frame(game[1], gameUs[1]);
        // EP1ReTraced showing the game's frames: the newest finished, its menu over it (frame generation
        // tagged with this frame's depth and motion).
        // (presented while its window is hidden too: nothing seen, but Streamline's bookkeeping runs at presents)
        if (hostPresents && game[0].image &&
            !renderer.presentHostFrame(game[0].image, gameUnder, game[0].extent, game[0].mode == 2, game[0].paperWhite))
            needsResize = true;
        pictureLink.releaseCapture(gpu);
    };

    bool running = true;
    uint64_t startTicks = SDL_GetTicksNS();
    uint64_t lastTicks = startTicks;
    float titleTimer = 0.0f;
    uint32_t framesSinceTitle = 0;

    // Actions shared by the keyboard shortcuts and the F10 menu.
    bool settingsChanged = false;
    auto setDlssMode = [&](Streamline::UpscaleMode mode) {
        if (!streamline.dlssSupported()) return;
        // Ray Reconstruction always runs DLSS (Off would become DLAA), so Off turns it
        // off too and the SVGF denoiser takes over at native resolution. R brings it back.
        bool rayReconstruction = renderer.rayReconstruction() && mode != Streamline::UpscaleMode::Off;
        if (!rayReconstruction && renderer.rayReconstruction()) {
            denoise = true;
            restoreRayReconstruction = false;
            settingsChanged = true;
        }
        renderer.setUpscaleMode(mode, rayReconstruction);
        printUpscaler();
    };
    auto setRayReconstruction = [&](bool on) {
        if (!streamline.rayReconstructionSupported() || on == renderer.rayReconstruction()) return;
        renderer.setUpscaleMode(renderer.upscaleMode(), on);
        restoreRayReconstruction = false;
        settingsChanged = true;
        printUpscaler();
    };
    auto toggleDenoise = [&] {
        // With Ray Reconstruction active, off means raw samples through plain DLSS
        // upscaling; toggling again brings RR back.
        if (renderer.rayReconstruction()) {
            setRayReconstruction(false);
            denoise = false;
            restoreRayReconstruction = true;
        } else if (!denoise && restoreRayReconstruction) {
            setRayReconstruction(true);
        } else {
            denoise = !denoise;
        }
        settingsChanged = true;
    };
    auto setFrameGeneration = [&](bool on) {
        if (!streamline.frameGenSupported() || on == wantFrameGen) return;
        wantFrameGen = on;
        needsResize = true; // the swapchain is recreated whenever FG is switched
    };
    auto setHdr = [&](bool on) {
        if (gameHosted) on = false; // the game shows EP1ReTraced's picture as SDR
        hdrChoice = on ? 1 : 0; // (the user's: kept, over what the display says)
        if (on == wantHdr) return;
        wantHdr = on;
        needsResize = true;
        if (wantHdr && !gpu.hdrSupported) std::printf("HDR10 is not supported on this display\n");
    };
    // The left Alt held (the selection's: Alt+click, the selection shown in its colours, the cursor freed).
    // Inside the game EP1ReTraced's window gets no keys: the game's, which the DLL hands over while
    // EP1ReTraced's menu is open (the game gets none of them then), as the menu's ImGui has them.
    // (Only while it is open: its Alt let go after it closed goes to the game, never to the menu.)
    // In photo mode (free flight) its keys are EP1ReTraced's too: its Alt, the DLL showing the pointer.
    auto ctrlHeld = [&] {
        if (!pictureOut) return (SDL_GetModState() & SDL_KMOD_LALT) != 0;
        return (menuOpen && ImGui::GetIO().KeyAlt) || (photo && photoKeys[0x12]);
    };

    while (running) {
        // Frame token; Reflex sleep only on the desktop. (EP1ReTraced showing the game's frames: below, when a
        // frame is drawn, so that its present, which comes once the game has drawn over it, shares it.)
        if (!hostPresents) streamline.beginFrame(true);
        settingsChanged = false;
        int clickButton = 0;
        if (mouseLookSettle > 0) --mouseLookSettle;
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            // (--no-input: only quitting and the window's own events)
            if (noInput && event.type != SDL_EVENT_QUIT &&
                !(event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST))
                continue;
            // Alt+Enter: fullscreen (borderless, the whole screen) or a window.
            if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_RETURN && (event.key.mod & SDL_KMOD_ALT) &&
                !event.key.repeat) {
                static bool fullscreen = false;
                fullscreen = !fullscreen;
                SDL_SetWindowFullscreen(window, fullscreen);
                continue;
            }
            if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_LALT && !event.key.repeat && !menuOpen)
                menuOpen = menuHeld = true; // (and on to the menu, as any key)
            if (event.type == SDL_EVENT_KEY_UP && event.key.key == SDLK_LALT && menuHeld) menuOpen = menuHeld = false;
            if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
                ((event.key.mod & SDL_KMOD_LALT) || !ImGui::GetIO().WantTextInput)) {
                // EP1ReTraced's shortcuts, the same inside the game with the left Alt (the Keys tab
                // lists them); on its own Alt is not needed (but for a menu field being typed in).
                bool used = true;
                switch (event.key.key) {
                case SDLK_M:
                    if (menuHeld) menuHeld = false; // (held open: now open for good)
                    else menuOpen = !menuOpen;
                    break;
                case SDLK_P:
                    // (on its own, but following the game's race: the camera; else the comparison, as O / U)
                    if (!pictureOut && gameLink.live() && gameLink.state().racing && swe1rModel >= 0) cycleCamera();
                    else if (!pictureOut) wipeToward(100.0f);
                    else cycleCamera();
                    break;
                case SDLK_O:
                    if (pictureOut) used = false;
                    else wipeToward(0.0f); // (inside the game the DLL counts O / P / U without Alt)
                    break;
                case SDLK_U:
                    if (pictureOut) used = false;
                    else wipeToward(50.0f);
                    break;
                case SDLK_I: photoShot = true; break;
                case SDLK_F: // (as in the game: Alt+F the stats, F alone the headlights; the DLL counts it there)
                    if (event.key.mod & SDL_KMOD_LALT) showStats = !showStats;
                    else if (pictureOut) used = false;
                    else toggleLamp();
                    break;
                case SDLK_T: tagShot = !pictureOut; break;
                case SDLK_R: toggleRecording(); break;
                case SDLK_L: toggleFlight(); break; // (in the game Alt+L is the DLL's: a session capture)
                default: used = false; break;
                }
                if (used) continue;
            }
            if (replaying && event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && !ImGui::GetIO().WantCaptureKeyboard &&
                (event.key.key == SDLK_SPACE || event.key.key == SDLK_RIGHT || event.key.key == SDLK_LEFT || event.key.key == SDLK_HOME)) {
                // The recording: Space pauses it, Left / Right step a frame (Shift: 5 seconds), Home
                // goes back to its start.
                if (event.key.key == SDLK_SPACE) replayPaused = !replayPaused;
                else if (event.key.key == SDLK_HOME) replayHome = true;
                else if (event.key.mod & SDL_KMOD_SHIFT) replayJump += event.key.key == SDLK_LEFT ? -5.0 : 5.0;
                else replayStep += event.key.key == SDLK_LEFT ? -1 : 1, replayPaused = true;
                continue;
            }
            if (ui.processEvent(event)) continue; // the menu has the mouse / keyboard
            switch (event.type) {
            case SDL_EVENT_QUIT: running = false; break;
            case SDL_EVENT_MOUSE_MOTION:
                // Free fly: the mouse looks around, like a first person game (the cursor is
                // captured while the menu is closed).
                if (mouseLook && mouseLookSettle == 0) {
                    flyCamera.unroll();
                    flyCamera.yaw += event.motion.xrel * 0.004f;
                    flyCamera.pitch = std::clamp(flyCamera.pitch - event.motion.yrel * 0.004f, -1.5f, 1.5f);
                }
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: needsResize = true; break;
            case SDL_EVENT_WINDOW_HDR_STATE_CHANGED:
            case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
                displayHdr = queryHdr();
                // (HDR when the display is, unless the user chose; never inside the game)
                wantHdr = !gameHosted && hdrChoice != 0 && (displayHdr.enabled || hdrChoice == 1);
                needsResize = true;
                break;
            case SDL_EVENT_MOUSE_WHEEL:
                flySpeed = std::clamp(flySpeed * std::pow(1.2f, event.wheel.y), 0.1f, 2000.0f);
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                clickButton = event.button.button;
                // (not on the menu: it would have taken the event)
                if (event.button.button == SDL_BUTTON_RIGHT && menuOpen) rightLook = true;
                break;
            case SDL_EVENT_KEY_DOWN:
                if (event.key.repeat) break;
                switch (event.key.key) {
                case SDLK_ESCAPE: running = false; break;
                default: break;
                }
                break;
            default: break;
            }
        }

        if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) {
            SDL_Delay(16);
            continue;
        }
        if (pictureOut) {
            // Says EP1ReTraced is alive, opens the game's textures, hands finished pictures over; then
            // waits for the game to take the last one before making another.
            pictureLink.watchGame(gamePid);
            pictureLink.poll(gpu);
            if (pictureLink.gameExited()) running = false; // nothing to show it in any more
            if (!pictureLink.unusable().empty()) {
                // (the game then draws on its own: nothing of EP1ReTraced's is asked for any more)
                std::printf("SWE1R picture: %s: EP1ReTraced stops\n", pictureLink.unusable().c_str());
                running = false;
            }
            // One picture per game frame: none while the last is not taken yet or still copying, nor
            // until the game has a new frame (its state: what the picture is made from), unless
            // the game stands still (photo mode, paused).
            const Swe1rPicture* block = pictureLink.block();
            const bool photo = block && block->photo;
            const bool sameGameFrame = !photo && gameLink.live() && pictureFrameMade != 0 && gameLink.latestFrame() + 1 == pictureFrameMade;
            // In step, a frame the game drew its own world in: no picture of its state will be shown, and
            // the next frame waits for one of its own (drawing this one would only delay it).
            const bool unusedState = !photo && gameLink.live() && block && block->unusedStateFrame != 0 &&
                                     gameLink.latestFrame() == block->unusedStateFrame;
            // EP1ReTraced showing the game's frames: its window placed where the game's frame goes, shown once
            // pictures flow (the game then presents nothing), and each frame the game finishes shown.
            if (hostPresents) {
                if (block && block->presentRect[2] > 0 && block->presentRect[3] > 0)
                    hostWindow.place(block->presentRect[0], block->presentRect[1], block->presentRect[2], block->presentRect[3]);
                // Offered once pictures flow (and while the game's textures are open); shown for the frames
                // with EP1ReTraced's 3D under them, as the game says (a video, a menu without 3D: the game's own).
                static bool hostOffered = false;
                hostOffered = pictureLink.ready() && (hostOffered || pictureLink.flowing());
                pictureLink.setTracerPresents(hostOffered);
                const bool show = hostOffered && block && block->hostShown != 0;
                hostWindow.show(show);
                // Its swapchain in HDR10 when the game's frames are in HDR (float, highlights above 1).
                const bool hdrFrames = pictureLink.hdr() && gpu.hdrSupported;
                if (hdrFrames != wantHdr) {
                    wantHdr = hdrFrames;
                    needsResize = true;
                }
                int hostWidth = 0, hostHeight = 0;
                if (show && hostWindow.size(hostWidth, hostHeight) &&
                    (uint32_t(hostWidth) != gpu.vkbSwapchain.extent.width || uint32_t(hostHeight) != gpu.vkbSwapchain.extent.height))
                    needsResize = true;
                serveGameFrames();
            }
            if (pictureLink.waitingForGame() || pictureLink.copying() || sameGameFrame || unusedState) {
                // Still drawing its track and pods, for when the game goes on (it pauses in the background).
                gameLink.setReplaceWorld(replacingGameWorld);
                SDL_DelayPrecise(250000); // (a quarter of a millisecond: the game's frames are ~5 ms)
                continue;
            }
            if (hostPresents) streamline.beginFrame(false); // (the game paces it)
        }
        const uint64_t workStart = SDL_GetTicksNS(); // (this frame's CPU time from here, its waits left out)

        uint64_t ticks = SDL_GetTicksNS();
        float dt = float(ticks - lastTicks) * 1e-9f;
        lastTicks = ticks;
        // Recording at a fixed rate on its own, time locked to it: each frame exactly one of the
        // video's (smooth, however long EP1ReTraced takes; the view slows down meanwhile).
        const bool timeLocked = !gameHosted && !movie.active() && recorder.recording() && !recordSettings.variableRate && recordSettings.lockTime;
        if (timeLocked) dt = 1.0f / float(std::max(recordSettings.fps, 1u));
        if (movie.active()) {
            dt = 1.0f / movie.fps();
            if (const std::array<float, 7>* c = movie.camera()) {
                flyCamera.lookAt(Vec3{(*c)[0], (*c)[1], (*c)[2]}, Vec3{(*c)[3], (*c)[4], (*c)[5]});
                flyCamera.fovDeg = (*c)[6];
            }
        }
        if (film.file && !film.replayed) {
            dt = 1.0f / film.fps;
            const auto p = film.at(film.count > 1 ? float(std::max(film.frame, 0)) / float(film.count - 1) : 0.0f);
            flyCamera.lookAt(Vec3{p[0], p[1], p[2]}, Vec3{p[3], p[4], p[5]});
            flyCamera.fovDeg = p[6];
        }
        if (replaying) {
            // The recording's next frame (its time the clock's step): towards the next picture asked
            // for (from a little before it, jumping there when far), held there; else played on.
            const size_t before = replay.index(), last = replay.frameCount() - 1;
            size_t next = before;
            bool jumped = false;
            if (film.file && film.replayed) {
                // (a video's frame: the recording's at its time)
                next = 0;
                while (next < last && replay.time(next + 1) <= film.time()) ++next;
                replayPaused = true;
            } else if (replayFollowsHost) {
                // The frame the DLL's player shows.
                const uint32_t wanted = pictureLink.block() ? pictureLink.block()->replayFrame : 0u;
                if (wanted) next = replay.indexOf(wanted - 1);
                jumped = next < before || next > before + 8;
            } else if (replayHoldLeft > 0) {
                // Held until EP1ReTraced shows the game's view (its track or menu loaded, nothing still
                // loading in the background), then counted.
                if ((replayReadyLast && !pendingLoad.valid()) || ++replayHoldWait > 240) --replayHoldLeft;
                if (replayHoldLeft == 0) takeReplayShot();
            } else if (replayShotNext < replayShots.size()) {
                // (--replay-moving: played to from further back, the picture taken as it arrives, moving)
                const size_t target = replayShots[replayShotNext].first;
                const size_t back = replayMoving ? 240 : 30;
                const size_t warm = std::min(replay.sessionStart(target), target > back ? target - back : size_t(0));
                if (target < before || warm > before + 1) next = warm, jumped = true;
                else next = std::min(before + size_t(replaySpeed), target);
                if (next == target && replayMoving) {
                    // Its view shown by then: the picture now (its motion the last frame's); else again
                    // from further back.
                    if (replayReadyLast && !pendingLoad.valid()) takeReplayShot();
                    else next = warm, jumped = true;
                } else if (next == target) {
                    replayHoldLeft = replayHold;
                    replayHoldWait = 0;
                }
            } else if (replayHome || replayJump != 0.0) {
                // Back to the start, or seconds back or ahead (from the photo session's start when in
                // one: its flying plays from there).
                const double to = replayHome ? replay.time(0) : std::max(replay.time(0), replay.time(before) + replayJump);
                size_t at = 0;
                while (at < last && replay.time(at + 1) <= to) ++at;
                next = replay.sessionStart(at);
                replayClock = replay.time(next);
                jumped = true;
            } else if (replayStep != 0) {
                next = size_t(std::clamp<long long>(static_cast<long long>(before) + replayStep, 0, static_cast<long long>(last)));
                replayClock = replay.time(next);
                jumped = next < before;
            } else if (!replayPaused) {
                // Watched: at the recording's own pace (times --replay-speed).
                replayClock = std::max(replayClock, replay.time(before)) + double(std::min(dt, 0.25f)) * replaySpeed;
                while (next < last && replay.time(next + 1) <= replayClock) ++next;
            }
            replayStep = 0;
            replayJump = 0.0;
            replayHome = false;
            pictureLink.setPictureFrame(replay.frame(next).index + 1);
            if (next != before) {
                replay.go(next);
                for (const swe1r::Replay::Tag& t : replay.tags())
                    if (t.frame > before && t.frame <= next) std::printf("Replay: %s (frame %u)\n", t.name.c_str(), t.frame);
            }
            dt = next == before ? 0.0f : next > before && !jumped ? std::clamp(float(replay.time(next) - replay.time(before)), 0.0f, 0.25f)
                                                                  : 1.0f / 60.0f;
            if (film.file) dt = 1.0f / film.fps;
        }
        if (quitAfterSeconds > 0.0f && float(ticks - startTicks) * 1e-9f > quitAfterSeconds) running = false;
        // (Alt held over a scene: the cursor free to Alt+click textures into the selection)
        const bool selectingTextures = (swe1rModel >= 0 || menuScene) && ctrlHeld();
        // The menu open: the right button held looks around (until it is let go, wherever the cursor
        // is then: its state read, not its event, which the menu may take), the menu left alone
        // meanwhile (no hovering, no clicks).
        if (rightLook && (!(SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_RMASK) || !menuOpen)) rightLook = false;
        if (rightLook) ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouse;
        else ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_NoMouse;
        bool wantMouseLook = !noInput && cameraMode == CameraMode::Free && !gameHosted &&
                             ((!menuOpen && !selectingTextures) || rightLook);
        if (wantMouseLook != mouseLook) {
            mouseLook = wantMouseLook;
            SDL_SetWindowRelativeMouseMode(window, mouseLook);
            mouseLookSettle = 3; // capturing warps the cursor; ignore that jump
        }
        // Cameras.
        static const bool noKeys[SDL_SCANCODE_COUNT] = {};
        const bool* cameraKeys = noInput ? noKeys : SDL_GetKeyboardState(nullptr);
        if (!pictureOut && menuHeld && !cameraKeys[SDL_SCANCODE_LALT]) menuOpen = menuHeld = false; // (let go unseen)
        static bool hostShortcutsSeen = false;
        static uint32_t pictureRequestsSeen = 0, recordTogglesSeen = 0, originalSeen = 0, pathTracedSeen = 0, halfSeen = 0, lampSeen = 0;
        const Swe1rPicture* hostBlock = replaying ? &replay.block() : pictureOut ? pictureLink.block() : nullptr;
        if (hostBlock) {
            // Photo mode: the game's keys and mouse are EP1ReTraced's, free fly from the game's camera.
            const Swe1rPicture& block = *hostBlock;
            if (pictureOut) {
                // EP1ReTraced's shortcuts pressed in the game (the DLL counts them): Alt+I, Alt+R, O, P, U, F.
                if (!hostShortcutsSeen) {
                    hostShortcutsSeen = true;
                    pictureRequestsSeen = block.pictureRequests;
                    recordTogglesSeen = block.recordToggles;
                    originalSeen = block.originalRequests;
                    pathTracedSeen = block.pathTracedRequests;
                    halfSeen = block.halfRequests;
                    lampSeen = block.lampRequests;
                }
                if (block.lampRequests != lampSeen) toggleLamp();
                lampSeen = block.lampRequests;
                if (block.originalRequests != originalSeen) wipeToward(0.0f);
                if (block.pathTracedRequests != pathTracedSeen) wipeToward(100.0f);
                if (block.halfRequests != halfSeen) wipeToward(50.0f);
                halfSeen = block.halfRequests;
                originalSeen = block.originalRequests;
                pathTracedSeen = block.pathTracedRequests;
                if (block.pictureRequests != pictureRequestsSeen) photoShot = true;
                if (block.recordToggles != recordTogglesSeen) toggleRecording();
                pictureRequestsSeen = block.pictureRequests;
                recordTogglesSeen = block.recordToggles;
            }
            const bool nowPhoto = block.photo != 0;
            if (nowPhoto != photo) {
                photo = nowPhoto;
                std::fill(std::begin(photoKeys), std::end(photoKeys), false);
                photoKeysSeen = block.keyCount;
                photoMouseSeen[0] = block.mouseDelta[0];
                photoMouseSeen[1] = block.mouseDelta[1];
                photoWheelSeen = block.wheel;
                setCamera(photo ? CameraMode::Free : CameraMode::Game);
                std::printf("SWE1R: photo mode %s\n", photo ? "on" : "off");
            }
            if (photo && !block.menuOpen) {
                uint32_t count = block.keyCount;
                if (count - photoKeysSeen > SWE1R_PICTURE_KEYS) photoKeysSeen = count - SWE1R_PICTURE_KEYS;
                for (; photoKeysSeen != count; ++photoKeysSeen) {
                    const uint32_t e = block.keys[photoKeysSeen % SWE1R_PICTURE_KEYS];
                    if (e & SWE1R_KEY_CHAR) continue;
                    const uint32_t vk = e & 0xff;
                    const bool down = (e & SWE1R_KEY_DOWN) != 0;
                    photoKeys[vk] = down;
                }
                flyCamera.unroll();
                flyCamera.yaw += float(block.mouseDelta[0] - photoMouseSeen[0]) * 0.003f;
                flyCamera.pitch = std::clamp(flyCamera.pitch - float(block.mouseDelta[1] - photoMouseSeen[1]) * 0.003f, -1.5f, 1.5f);
                flySpeed = std::clamp(flySpeed * std::pow(1.2f, float(block.wheel - photoWheelSeen) / 120.0f), 0.1f, 2000.0f);
            } else {
                photoKeysSeen = block.keyCount;
                std::fill(std::begin(photoKeys), std::end(photoKeys), false);
            }
            photoMouseSeen[0] = block.mouseDelta[0];
            photoMouseSeen[1] = block.mouseDelta[1];
            photoWheelSeen = block.wheel;
        }
        // (looking around with the right button: the keys move, even with a field of the menu active)
        bool cameraTyping = ImGui::GetIO().WantCaptureKeyboard && !rightLook;
        {
            // Free fly: WASD move along the view, E / Q rise and sink, Shift doubles the speed, Ctrl
            // halves it (the wheel sets it); the mouse (captured) looks around.
            auto held = [&](SDL_Scancode code, int virtualKey) {
                if (!gameHosted) return cameraKeys[code];
                // Inside the game (photo mode): the game's keys; Shift and Ctrl either side.
                const int vk = virtualKey == 0xA0 ? 0x10 : virtualKey == 0xA2 ? 0x11 : virtualKey;
                return photo && vk >= 0 && vk < 256 && photoKeys[vk];
            };
            // (Up and down too.)
            // A controller too (PadFly): on its own while EP1ReTraced's window has the focus, inside the
            // game in photo mode.
            const bool padActive = !noInput && cameraMode == CameraMode::Free &&
                                   (pictureOut ? photo : (!replaying || photo) && SDL_GetKeyboardFocus() == window);
            padFly.update(dt, padActive);
            if (pictureOut) {
                // The controller as the game's (at rest while EP1ReTraced has it: its menu, photo mode), the game's
                // force feedback played on it.
                Swe1rPicture* block = const_cast<Swe1rPicture*>(pictureLink.block()); // (shared memory: written here)
                padLink.update(block, padFly.gamepad(), padActive || photo || (block && block->menuOpen));
                static uint32_t headlightSeen = 0;
                if (padLink.headlightPresses != headlightSeen) toggleLamp();
                headlightSeen = padLink.headlightPresses;
            }
            flySpeed = std::clamp(flySpeed * std::pow(2.0f, padFly.speedChange * dt), 0.1f, 2000.0f); // (x2 a second)
            if (padFly.yaw != 0.0f || padFly.pitch != 0.0f) flyCamera.unroll();
            flyCamera.yaw += padFly.yaw;
            flyCamera.fovDeg = std::clamp(flyCamera.fovDeg * std::pow(2.0f, padFly.zoom * dt), 15.0f, 100.0f); // (x2 a second)
            flyCamera.pitch = std::clamp(flyCamera.pitch + padFly.pitch, -1.5f, 1.5f);
            float speed = flySpeed * (held(SDL_SCANCODE_LSHIFT, 0xA0) ? 2.0f : 1.0f) * (held(SDL_SCANCODE_LCTRL, 0xA2) ? 0.5f : 1.0f) *
                          padFly.speedFactor * dt;
            Vec3 f = flyCamera.forward(), r = flyCamera.right();
            Vec3 move{0.0f, 0.0f, 0.0f};
            if (!cameraTyping) {
                move = move + f * (float(held(SDL_SCANCODE_W, 'W')) - float(held(SDL_SCANCODE_S, 'S')));
                move = move + r * (float(held(SDL_SCANCODE_D, 'D')) - float(held(SDL_SCANCODE_A, 'A')));
                move.y += float(held(SDL_SCANCODE_E, 0x45)) - float(held(SDL_SCANCODE_Q, 0x51));
            }
            move = move + f * padFly.move[0] + r * padFly.move[1];
            move.y += padFly.move[2];
            flyCamera.eye = flyCamera.eye + move * speed;
        }
        if (photo && replaying) {
            // (the track, once loaded, takes the game's camera: free again) The recording's flight, when it has it.
            if (cameraMode == CameraMode::Game && replayReadyLast && !pendingLoad.valid()) setCamera(CameraMode::Free);
            float c[7];
            const bool filmed = film.file && film.replayed;
            if (cameraMode == CameraMode::Free && replay.camera(filmed ? film.time() : replay.time(replay.index()), filmed ? film.smooth : 0.0, c)) {
                const float s = meshScene.sourceScale;
                const Vec3 eye{c[0] * s + meshScene.sourceShift[0], c[1] * s + meshScene.sourceShift[1], c[2] * s + meshScene.sourceShift[2]};
                flyCamera.lookAt(eye, eye + Vec3{c[3], c[4], c[5]});
                flyCamera.fovDeg = c[6];
            }
        }
        if (photo && pictureOut) {
            // Where it is, for a session capture (the moment its flying was worked out to: `ticks`).
            if (Swe1rPicture* block = const_cast<Swe1rPicture*>(pictureLink.block()); block && meshScene.sourceScale > 0.0f) {
                const float s = meshScene.sourceScale;
                const Vec3 look = flyCamera.forward();
                const float c[7] = {(flyCamera.eye.x - meshScene.sourceShift[0]) / s, (flyCamera.eye.y - meshScene.sourceShift[1]) / s,
                                    (flyCamera.eye.z - meshScene.sourceShift[2]) / s, look.x, look.y, look.z, flyCamera.fovDeg};
                const uint32_t count = block->photoCameraCount & ~1u;
                block->photoCameraCount = count + 1;
                std::atomic_thread_fence(std::memory_order_seq_cst);
                for (int i = 0; i < 7; ++i) block->photoCamera[i] = c[i];
                block->photoCameraTime = int64_t(SDL_GetPerformanceCounter()) -
                                         int64_t(double(SDL_GetTicksNS() - ticks) * 1e-9 * double(SDL_GetPerformanceFrequency()));
                std::atomic_thread_fence(std::memory_order_seq_cst);
                block->photoCameraCount = count + 2;
            }
        }
        const float clockDt = gamePaused ? 0.0f : dt;
        animationTime += clockDt;
        if (dayCycle) timeOfDay += clockDt * dayCycleSpeed;
        if (windEnabled) {
            windDrift[0] += std::cos(windDirectionDeg * DegToRad) * windSpeed * clockDt;
            windDrift[1] += std::sin(windDirectionDeg * DegToRad) * windSpeed * dt;
        }
        timeOfDay = std::fmod(timeOfDay + 24.0f, 24.0f);

        if (needsResize) {
            SDL_GetWindowSizeInPixels(window, &width, &height);
            if (hostPresents && !hostWindow.size(width, height)) width = height = 0;
            if (width <= 0 || height <= 0) continue;
            if (width > 16384 || height > 16384) { // a window Windows reports wrongly for a moment
                std::printf("Resize: %d x %d ignored\n", width, height);
                continue;
            }
            std::printf("Resize: %d x %d\n", width, height);
            // Frame generation must be off while the swapchain is replaced, and its
            // plugin is only loaded when FG is wanted (it wraps the swapchain).
            bool frameGenChanged = wantFrameGen != streamline.frameGenLoaded();
            if (streamline.frameGenEnabled()) streamline.setFrameGen(false);
            vkDeviceWaitIdle(gpu.device);
            bool wasHdr = gpu.hdrActive;
            if (frameGenChanged) {
                gpu.destroySwapchain();
                streamline.setFrameGenLoaded(wantFrameGen);
            }
            if (!gpu.createSwapchain(uint32_t(width), uint32_t(height), wantHdr, vsync && (!pictureOut || hostPresents))) {
                static uint64_t retries = 0;
                if (retries++ % 500 == 0) std::printf("Resize: no surface to present to yet, trying again\n");
                SDL_Delay(10);
                continue; // needsResize stays: the next frame tries again
            }
            renderer.onSwapchainRecreated();
            if (wantFrameGen) streamline.setFrameGen(true);
            if (frameGenChanged) printUpscaler();
            if (gpu.hdrActive != wasHdr) std::printf("Output: %s\n", outputName(gpu.hdrActive));
            needsResize = false;
            accumulatedFrames = 0;
        }
        float aspect = float(width) / float(height);

        // The mouse's ray (a click with the SWE1R tab open picks the texture there).
        float mouseX = 0.0f, mouseY = 0.0f;
        SDL_GetMouseState(&mouseX, &mouseY);
        int windowW = 1, windowH = 1;
        SDL_GetWindowSize(window, &windowW, &windowH);
        float rayAspect = aspect;
        if (pictureOut && pictureLink.block() && (pictureLink.block()->menuOpen || (photo && ctrlHeld()))) {
            // Inside the game: its cursor on the picture; a click (not on the menu) picks. (In photo
            // mode with Alt held too: the DLL shows the pointer then.)
            const Swe1rPicture& game = *pictureLink.block();
            const VkExtent2D picture = renderer.displayExtent();
            mouseX = float(game.cursor[0]);
            mouseY = float(game.cursor[1]);
            windowW = int(picture.width);
            windowH = int(picture.height);
            rayAspect = float(picture.width) / float(std::max(picture.height, 1u));
            if ((game.buttons & 1u) && !(gameButtonsSeen & 1u)) clickButton = SDL_BUTTON_LEFT;
            gameButtonsSeen = game.buttons;
        }
        float rayOrigin[3], rayDir[3];
        float ndcX = mouseX / float(windowW) * 2.0f - 1.0f, ndcY = 1.0f - mouseY / float(windowH) * 2.0f;
        if (mouseLook) ndcX = ndcY = 0.0f; // aim with the crosshair
        flyCamera.ray(ndcX, ndcY, rayAspect, rayOrigin, rayDir);
        if ((texturesTabOpen || ctrlHeld()) && (swe1rModel >= 0 || menuScene) && !editLights && // (editing lights: clicks are theirs)
            clickButton == SDL_BUTTON_LEFT && !ImGui::GetIO().WantCaptureMouse) {
            // The Textures tab open: a click in the scene picks the texture there to edit. An Alt+click
            // (into the selection or out of it) whatever is open.
            int texture = pickMeshTexture({rayOrigin[0], rayOrigin[1], rayOrigin[2]}, {rayDir[0], rayDir[1], rayDir[2]});
            if (eyedropper && selectedTexture >= 0 && (texture >= 0 || pictureOut)) {
                // Inside the game: the colour shown there (either side of a comparison); else the
                // texel there.
                if (setPickedColour(eyedropper, pictureOut && pictureLink.block() ? pictureLink.block()->cursorColor : pickedTexel) &&
                    (swe1rModel >= 0 || menuScene))
                    loadSwe1r(menuScene ? swe1r::NoTrack : swe1rModel);
                eyedropper = 0;
            } else if (texture >= 0 && ctrlHeld()) {
                // Alt+click: in or out of the selection (added: shown in the editor).
                if (!textureSelection.erase(texture)) {
                    textureSelection.insert(texture);
                    pickTexture(texture);
                    selectedUse = lastPickUse;
                }
            } else if (texture >= 0) {
                // A click: that texture alone is the selection, shown in the editor.
                textureSelection = {texture};
                if (texture != selectedTexture || lastPickUse != selectedUse) {
                    pickTexture(texture);
                    selectedUse = lastPickUse;
                }
            }
        }
        if (editLights && swe1rModel >= 0 && !menuScene && clickButton == SDL_BUTTON_LEFT && !ImGui::GetIO().WantCaptureMouse) {
            // Editing the track's lights: a click on a light's mark selects it; else the next click after "Move" moves
            // the selected one there; else a new light there (just off the surface), selected.
            const Vec3 o{rayOrigin[0], rayOrigin[1], rayOrigin[2]}, d{rayDir[0], rayDir[1], rayDir[2]};
            const float pixel = 2.0f * std::tan(0.5f * flyCamera.fovDeg * DegToRad) / float(std::max(windowH, 1));
            int nearest = -1;
            float nearestAngle = 14.0f * pixel; // (within 14 pixels of its mark)
            for (size_t i = 0; i < levelLights.size(); ++i) {
                float p[3];
                levellights::toScene(meshScene, levelLights[i].position, p);
                const Vec3 to{p[0] - o.x, p[1] - o.y, p[2] - o.z};
                const float along = dot(to, d);
                if (along <= 0.0f) continue;
                const float off = length(cross(to, d)) / along;
                if (off < nearestAngle) nearestAngle = off, nearest = int(i);
            }
            Vec3 point, normal;
            if (nearest >= 0 && !moveLightNext) {
                clickLight(nearest);
            } else if (pickMeshPoint(o, d, point, normal)) {
                const bool moving = moveLightNext && selectedLight >= 0 && selectedLight < int(levelLights.size());
                LevelLight l = moving ? levelLights[size_t(selectedLight)] : lightTemplate;
                // (off the surface by its size and a little more: its sphere clear of it)
                const float lift = (std::max(l.size, 0.05f) * 1.5f + 0.3f) * meshScene.sourceScale;
                const float at[3] = {point.x + normal.x * lift, point.y + normal.y * lift, point.z + normal.z * lift};
                levellights::toGame(meshScene, at, l.position);
                if (moving) {
                    // The selection moved together (as far as the one edited went: their shape kept).
                    const LevelLight& was = levelLights[size_t(selectedLight)];
                    const float delta[3] = {l.position[0] - was.position[0], l.position[1] - was.position[1], l.position[2] - was.position[2]};
                    for (int k : lightSelection)
                        if (k >= 0 && k < int(levelLights.size()))
                            for (int c = 0; c < 3; ++c) levelLights[size_t(k)].position[c] += delta[c];
                } else if (levelLights.size() < levellights::MaxLights) {
                    levelLights.push_back(l);
                    selectedLight = int(levelLights.size()) - 1;
                    lightSelection = {selectedLight};
                }
                moveLightNext = false;
            }
        }
        if (pickNext >= 0) {
            pickTexture(pickNext);
            selectedUse.clear(); // (picked from the menu: no one use)
            pickNext = -1;
        }
        // The texture shown in the editor is always one of the selection (what an edit goes to): a
        // texture picked alone is the selection; the shown one taken out (or none shown, another
        // track loaded), another selected one shown, one on this track first.
        if (selectedTexture >= 0 && textureSelection.empty()) {
            textureSelection.insert(selectedTexture);
        } else if (!textureSelection.empty() && !textureSelection.count(selectedTexture)) {
            const std::set<int> here(meshScene.materialTextures.begin(), meshScene.materialTextures.end());
            int show = *textureSelection.begin();
            for (int t : textureSelection)
                if (here.count(t)) { show = t; break; }
            pickTexture(show);
            selectedUse.clear();
        }
        // --swe1r-texture: that texture picked once there is a scene, in the open Textures tab.
        if (startTexture >= 0 && !meshScene.materials.empty()) {
            pickTexture(startTexture);
            startTexture = -1;
            startTab = "Textures";
        }

        if (replaying) gameLink.feed(replay.bridge());
        else gameLink.poll();
        // The game's mesh groups this frame (Swe1rBridge::instances), but for one frame outside a race:
        // after loading a model (a pod chosen) the game goes over every model it has, the menu's own
        // again among them, all at the origin, before this frame's real ones. Its camera has them behind
        // it; a path tracer does not (the menu's hangar taken from the first of them: a black frame). That
        // frame (the list more than doubled, over a hundred more) keeps the frame before's list.
        static std::vector<Swe1rBridgeInstance> listedKept;
        static uint32_t listedFrame = 0;
        static bool listedWarmUp = false;
        // A race's first frame does the same, the real ones among them: only those listed (hundreds at the origin, where an
        // ordinary race frame has none). Counted as copies, they had the scene made again a second into the race.
        static bool listedRaceWarmUp = false;
        if (gameLink.live() && gameLink.state().frame != listedFrame) {
            const Swe1rBridge& listing = gameLink.state();
            listedFrame = listing.frame;
            const uint32_t count = std::min<uint32_t>(listing.instanceCount, SWE1R_BRIDGE_MAX_INSTANCES);
            const size_t before = listedKept.size();
            listedWarmUp = !listing.racing && !listedWarmUp && before > 0 && count > before * 2 && count > before + 100;
            auto atOrigin = [](const Swe1rBridgeInstance& in) {
                return std::fabs(in.transform[9]) + std::fabs(in.transform[10]) + std::fabs(in.transform[11]) < 1e-3f;
            };
            const size_t origin = listing.racing ? size_t(std::count_if(listing.instances, listing.instances + count, atOrigin)) : 0;
            listedRaceWarmUp = origin > 50 && origin * 2 > count;
            if (listedRaceWarmUp) {
                listedKept.clear();
                std::remove_copy_if(listing.instances, listing.instances + count, std::back_inserter(listedKept), atOrigin);
                std::printf("SWE1R: game frame %u goes over all its models (%u groups): only the %zu placed ones\n", listing.frame, count,
                            listedKept.size());
            } else if (listedWarmUp) std::printf("SWE1R: game frame %u goes over all its models (%u groups): the frame before's kept\n",
                                          listing.frame, count);
            else listedKept.assign(listing.instances, listing.instances + count);
        }
        // This frame's groups: the game's, or the ones kept over its going over all its models.
        auto listed = [&](const Swe1rBridge& g, uint32_t& count) -> const Swe1rBridgeInstance* {
            if (g.racing ? listedRaceWarmUp : listedWarmUp) {
                count = uint32_t(listedKept.size());
                return listedKept.data();
            }
            count = std::min<uint32_t>(g.instanceCount, SWE1R_BRIDGE_MAX_INSTANCES);
            return g.instances;
        };
        {
            // Paused: the game's frames go on, but nothing it draws moves (its pods' parts, every mesh
            // group's place) for a few of them; anything moving again ends it. Compared with where
            // they were when the stillness began, within a hair: paused, the game still rounds some
            // places differently now and then (a track's part a last bit off every few frames), and
            // anything moving, however slowly, ends up beyond it.
            static uint32_t lastFrame = 0, stillFrames = 0;
            static std::vector<float> stillAt;
            const Swe1rBridge& game = gameLink.state();
            if (!gameLink.live()) {
                stillFrames = 0;
            } else if (game.frame != lastFrame) {
                lastFrame = game.frame;
                static std::vector<float> now;
                now.clear();
                const uint32_t instances = std::min<uint32_t>(game.instanceCount, SWE1R_BRIDGE_MAX_INSTANCES);
                for (uint32_t i = 0; i < instances; ++i)
                    now.insert(now.end(), std::begin(game.instances[i].transform), std::end(game.instances[i].transform));
                for (uint32_t i = 0; i < std::min<uint32_t>(game.podCount, SWE1R_BRIDGE_MAX_PODS); ++i)
                    for (const auto& part : game.pods[i].parts) now.insert(now.end(), std::begin(part), std::end(part));
                bool still = instances > 0 && now.size() == stillAt.size();
                for (size_t i = 0; still && i < now.size(); ++i)
                    still = std::fabs(now[i] - stillAt[i]) <= 1e-5f * std::max({1.0f, std::fabs(now[i]), std::fabs(stillAt[i])});
                if (still) {
                    ++stillFrames;
                } else {
                    stillFrames = 0;
                    stillAt.swap(now);
                }
            }
            gamePaused = stillFrames >= 3 || photo;
        }
        if (pictureOut) {
            // Rendered at the game's size, once its textures are open.
            VkExtent2D target = pictureLink.ready() ? pictureLink.extent() : VkExtent2D{};
            VkExtent2D current = renderer.displayExtent();
            if (target.width && (target.width != current.width || target.height != current.height)) {
                std::printf("SWE1R picture: rendering at %ux%u\n", target.width, target.height);
                renderer.setDisplayExtent(target);
                renderer.onSwapchainRecreated();
                // The menu as large (on the screen) as in EP1ReTraced's own window: the display's scale
                // for the share of the display's height the picture is shown at.
                float uiScale = SDL_GetWindowDisplayScale(window);
                if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window))) {
                    const float displayHeight = float(mode->h) * (mode->pixel_density > 0.0f ? mode->pixel_density : 1.0f);
                    if (displayHeight > 0.0f) uiScale *= float(target.height) / displayHeight;
                }
                ui.setScale(std::clamp(uiScale, 0.5f, 4.0f));
                accumulatedFrames = 0;
            }
        }
        pollSceneLoad();
        const bool followingRace = followGame && gameLink.live() && gameLink.state().racing;
        // A race starting (or another track's): the headlights on; without one (EP1ReTraced on its own), off on another track.
        static int raceTrack = -1;
        const int raceNow = followingRace && swe1rModel >= 0 && !menuScene ? swe1rModel : -1;
        const bool raceStarted = raceNow >= 0 && raceNow != raceTrack;
        raceTrack = raceNow;
        static int lampTrack = -1;
        if (raceStarted) lampWanted = true;
        else if (raceNow < 0 && (swe1rModel != lampTrack || menuScene)) lampWanted = false;
        lampTrack = swe1rModel;
        // The camera's frustum shape: the picture's (the game's back buffer in picture mode), or
        // the game's own frustum, stretched over the whole picture the way the game stretches it.
        float cameraAspect = aspect;
        if (pictureOut && renderer.displayExtent().height > 0)
            cameraAspect = float(renderer.displayExtent().width) / float(renderer.displayExtent().height);
        // The game's view is ours to draw once its race's track is the one loaded here and its
        // camera is set (at a race's start it is not yet: it would show from under the ground, or
        // the last race): until then the game shows its own picture.
        // Counted in the game's frames, not EP1ReTraced's (which come several times faster): the race's
        // first frame's camera is still swinging into place (a frame the game shows for ~10 ms and
        // EP1ReTraced would hold much longer).
        static int cameraReadyFrames = 0;
        static uint32_t cameraReadyGameFrame = 0;
        if (followingRace) {
            const Swe1rBridge& game = gameLink.state();
            int gameModel = -1;
            for (const swe1r::TrackInfo& t : swe1rTrackTable)
                if (t.planet == game.planet && t.planetTrackNumber == game.planetTrackNumber) gameModel = t.model;
            const float* m = game.camera;
            const float s = meshScene.sourceScale;
            const float eye[3] = {m[12] * s + meshScene.sourceShift[0], m[14] * s + meshScene.sourceShift[1], -m[13] * s + meshScene.sourceShift[2]};
            float basis = 0.0f;
            for (int k = 0; k < 12; ++k) basis += std::fabs(m[k]);
            bool inside = basis > 0.1f && (m[12] != 0.0f || m[13] != 0.0f || m[14] != 0.0f);
            for (int k = 0; k < 3; ++k) {
                const float margin = 0.25f * (meshMax[k] - meshMin[k]) + 1.0f;
                inside = inside && eye[k] >= meshMin[k] - margin && eye[k] <= meshMax[k] + margin;
            }
            // Its intro (a flyby, letterboxed: the race viewport shortened, its camera elsewhere): the
            // game's own picture until the race's view.
            const bool intro = game.viewports[1].rect[1] > 8;
            if (!(gameModel >= 0 && gameModel == swe1rModel && inside && !intro)) cameraReadyFrames = 0;
            else if (game.frame != cameraReadyGameFrame) ++cameraReadyFrames;
            cameraReadyGameFrame = game.frame;
        } else {
            cameraReadyFrames = 0;
        }
        const bool gameViewReady = cameraReadyFrames >= 2; // (from the race's second frame)
        // Outside a race, the menus' 3D (pods, characters, the shop's parts): the game shows it in the
        // race's viewport too (1), its models alone.
        const Swe1rBridge& gameState = gameLink.state();
        const bool followingMenu = followGame && gameHosted && gameLink.live() && !gameState.racing &&
                                   (gameState.viewports[1].flags & 1u) && gameState.instanceCount > 0;
        // (inside the game only while its pictures are being shown: never the game's world left out
        // for a picture that does not come)
        replacingGameWorld = replaceGameWorld && (!pictureOut || pictureLink.flowing()) &&
                             ((followingRace && swe1rModel >= 0 && gameViewReady) ||
                              (followingMenu && menuScene && cameraMode == CameraMode::Game));
        gameLink.setReplaceWorld(replacingGameWorld);
        if (replacingGameWorld != replayReadyLast)
            std::printf("SWE1R: the game's view is %s from game frame %u\n", replacingGameWorld ? "EP1ReTraced's" : "the game's own",
                        gameLink.state().frame);
        replayReadyLast = replacingGameWorld;
        if (replacingGameWorld && swe1rModel >= 0) {
            // The game's suns behind EP1ReTraced's track: 16 rays over each one's disc (about 1.5 degrees
            // across), against the track's static geometry, from the game's camera.
            int cover[2] = {-1, -1};
            const float* cam = gameLink.state().camera;
            const float s = meshScene.sourceScale;
            const float eye[3] = {cam[12] * s + meshScene.sourceShift[0], cam[14] * s + meshScene.sourceShift[1],
                                  -cam[13] * s + meshScene.sourceShift[2]};
            for (size_t i = 0; i < std::min<size_t>(swe1rSuns.size(), 2); ++i) {
                const float* d = swe1rSuns[i].direction;
                const Vec3 dir = normalize(Vec3{d[0], d[2], -d[1]});
                const Vec3 a = normalize(cross(dir, std::fabs(dir.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0})), b = cross(dir, a);
                int blocked = 0;
                for (int k = 0; k < 16; ++k) {
                    const float r = 0.013f * std::sqrt((float(k) + 0.5f) / 16.0f), phi = float(k) * 2.39996f;
                    const Vec3 ray = normalize(dir + a * (r * std::cos(phi)) + b * (r * std::sin(phi)));
                    const float to[3] = {eye[0] + ray.x * 4000.0f, eye[1] + ray.y * 4000.0f, eye[2] + ray.z * 4000.0f};
                    if (flareOccluder.blocked(eye, to)) ++blocked;
                }
                cover[i] = blocked * 4;
            }
            if (ownSun) cover[0] = cover[1] = 64; // (ours instead: the game's sprites and flares hidden)
            gameLink.setSunCover(cover[0], cover[1]);
        }
        {
            uint32_t mask[SWE1R_BRIDGE_MODEL_MASK_WORDS] = {};
            if (drawGameModels)
                for (int m : genericLoaded)
                    if (m >= 0 && m < 32 * SWE1R_BRIDGE_MODEL_MASK_WORDS) mask[m / 32] |= 1u << (m % 32);
            gameLink.setDrawnModels(mask);
        }
        // Started by the game, EP1ReTraced is its window from the start (its intro video has no 3D
        // frames to tell the link it is live, and the game must not see it lost the focus).
        gameLink.setPlayHere(followGame && gameLink.live());
        // Flying about during its race: the game's pod must not move with the keys.
        gameLink.setHoldGameInput(followingRace && cameraMode == CameraMode::Free);
        if (followingRace || followingMenu) {
            const Swe1rBridge& game = gameLink.state();
            // Its track (planet and track number -> model through the track table); in a menu, none.
            int model = followingMenu ? swe1r::NoTrack : -1;
            if (followingRace)
                for (const swe1r::TrackInfo& t : swe1rTrackTable)
                    if (t.planet == game.planet && t.planetTrackNumber == game.planetTrackNumber) model = t.model;
            const bool known = followingMenu || model >= 0;
            gameTrackModel = followingRace ? model : -1;
            const bool loaded = known && (followingMenu ? menuScene : !menuScene && model == swe1rModel);
            // Its pods: the scene is made again when they change (a new race).
            std::vector<int> podModels;
            for (uint32_t i = 0; followingRace && i < std::min<uint32_t>(game.podCount, SWE1R_BRIDGE_MAX_PODS); ++i)
                podModels.push_back(game.pods[i].podModel);
            if (known && (!loaded || podModels != livePodModels)) {
                if (followingMenu) std::printf("SWE1R: the game's menu shows 3D\n");
                else std::printf("SWE1R: the game races on %s (model %d) with %zu pods\n",
                                 swe1r::trackName(model) ? swe1r::trackName(model) : "?", model, podModels.size());
                livePodModels = podModels;
                genericGroups.clear();
                genericWhole.clear();
                menuRacersAdded = false;
                genericDirty = false;
                materialFirstSeen.clear(); // (another scene: its materials' scroll from what they are then)
                materialScrolls.clear();
                if (loadSwe1r(model) && !(replaying && hasEye)) setCamera(CameraMode::Game); // a new race or menu: its camera (a replay with --eye: that one)
            }
            // Back to its camera when we left it only because the game stopped for a while
            // (it pauses in the background).
            if (loaded && leftGameCamera && cameraMode == CameraMode::Free) setCamera(CameraMode::Game);
            leftGameCamera = false;
            // The game's other models: every mesh group it drew of them, counted; a new one, or more
            // of one than there are copies, makes the scene again a moment later.
            if (loaded && drawGameModels) {
                if (modelKinds.empty()) modelKinds = swe1r::modelKinds(swe1rDir);
                std::map<std::pair<int, uint32_t>, int> seen;
                CharacterCopies characters;
                uint32_t listedCount = 0;
                const Swe1rBridgeInstance* listedGroups = listed(game, listedCount); // (see listedKept)
                for (uint32_t i = 0; i < listedCount; ++i) {
                    const Swe1rBridgeInstance& in = listedGroups[i];
                    if (in.model < 0 || in.model >= 32 * SWE1R_BRIDGE_MODEL_MASK_WORDS || size_t(in.model) >= modelKinds.size()) continue;
                    const std::string& kind = modelKinds[size_t(in.model)];
                    if (kind == "Trak") continue; // drawn already
                    int& count = seen[{in.model, in.node}];
                    count = kind == "Pupp" ? std::max(count, int(characters.of(in.model, in.node)) + 1) : count + 1;
                }
                const uint64_t now = SDL_GetTicks();
                for (const auto& [key, count] : seen) {
                    int& copies = genericGroups[key];
                    if (count <= copies) continue;
                    // Room to grow, generously: every growth rebuilds the whole scene (a hitch), and copies
                    // (debris, effects) keep coming once they start.
                    copies = std::min(std::max({count * 2, copies * 4, 4}), 64);
                    int& most = mostCopies[key.first];
                    most = std::max(most, copies);
                    genericDirty = true;
                    genericDirtyMs = now;
                }
                // The menus' 3D (pod selection): every racer's pod, cockpit and pilot from the start (the
                // pods 'Podd', cockpits 'MAlt', pilots 'Pupp' 86-113, small), one scene made as the menu
                // opens: a pod chosen is in it already (else each new one was added as the game loaded it,
                // a scene made again each time, the pod missing a moment).
                if (followingMenu && !menuRacersAdded) {
                    menuRacersAdded = true;
                    size_t added = 0;
                    for (size_t m = 0; m < modelKinds.size(); ++m) {
                        const std::string& kind = modelKinds[m];
                        const bool racer = kind == "Podd" || kind == "MAlt" || (kind == "Pupp" && m >= 86 && m <= 113);
                        if (!racer || genericWhole.count(int(m))) continue;
                        genericWhole.insert(int(m));
                        auto nodes = modelGroupNodes.find(int(m));
                        if (nodes == modelGroupNodes.end()) nodes = modelGroupNodes.emplace(int(m), swe1r::meshGroupNodes(swe1rDir, int(m))).first;
                        // (two of each: the game draws some of a cockpit twice as a pod is chosen)
                        for (uint32_t node : nodes->second)
                            if (genericGroups.try_emplace({int(m), node}, 2).second) genericDirty = true;
                        ++added;
                    }
                    std::printf("SWE1R: the menu's scene with every racer's pod, cockpit and pilot (%zu models)\n", added);
                }
                // Every model the game has loaded (for this race or menu, before it draws them): all
                // their mesh groups, ready before the game draws any (the DLL gives the file's offsets).
                for (uint32_t i = 0; i < std::min<uint32_t>(game.loadedModelCount, SWE1R_BRIDGE_LOADED_MODELS); ++i) {
                    const int m = game.loadedModels[i];
                    if (m < 0 || size_t(m) >= modelKinds.size() || modelKinds[size_t(m)] == "Trak" || genericWhole.count(m)) continue;
                    genericWhole.insert(m);
                    auto nodes = modelGroupNodes.find(m);
                    if (nodes == modelGroupNodes.end()) nodes = modelGroupNodes.emplace(m, swe1r::meshGroupNodes(swe1rDir, m)).first;
                    for (uint32_t node : nodes->second)
                        if (genericGroups.try_emplace({m, node}, firstCopies(m)).second) genericDirty = true;
                }
                // A model drawn but not listed as loaded: all its mesh groups too, at the offsets the
                // game uses (the shift of one it drew, for a DLL that gives the buffer's).
                for (const auto& [key, count] : seen) {
                    const int m = key.first;
                    if (genericWhole.count(m) || (key.second & SWE1R_BRIDGE_NODE_BY_MESH)) continue;
                    genericWhole.insert(m);
                    auto nodes = modelGroupNodes.find(m);
                    if (nodes == modelGroupNodes.end()) nodes = modelGroupNodes.emplace(m, swe1r::meshGroupNodes(swe1rDir, m)).first;
                    int64_t shift = 0;
                    for (int s : {0, 4, -4, 8, -8, 12, -12, 16, -16})
                        if (std::binary_search(nodes->second.begin(), nodes->second.end(), uint32_t(int64_t(key.second) - s))) {
                            shift = s;
                            break;
                        }
                    for (uint32_t node : nodes->second) {
                        if (genericGroups.try_emplace({m, uint32_t(int64_t(node) + shift)}, firstCopies(m)).second) genericDirty = true;
                    }
                }
                if (genericDirty) { // at once: what the game draws of it is EP1ReTraced's from the next frame
                    genericDirty = false;
                    std::printf("SWE1R: %zu of the game's mesh groups in the scene (%zu models)\n", genericGroups.size(), genericWhole.size());
                    reloadInBackground();
                }
            }
            // Its camera: game space (z up) -> scene space, as the track was loaded.
            if (loaded && cameraMode == CameraMode::Game) {
                const float* m = game.camera;
                const float s = meshScene.sourceScale;
                auto direction = [](const float* v) { return Vec3{v[0], v[2], -v[1]}; };
                flyCamera.eye = Vec3{m[12] * s + meshScene.sourceShift[0], m[14] * s + meshScene.sourceShift[1],
                                     -m[13] * s + meshScene.sourceShift[2]};
                flyCamera.fixedBasis = true;
                flyCamera.fixedForward = normalize(direction(m + 4));
                flyCamera.fixedUp = normalize(direction(m + 8));
                // Its angle is horizontal for the viewport's shape (0x482f10): the vertical one from it.
                float w = float(game.viewport[2] - game.viewport[0]), h = float(game.viewport[3] - game.viewport[1]);
                float gameAspect = h > 0.0f ? w * game.aspectRatio / h : 4.0f / 3.0f;
                if (game.fovDegrees > 1.0f && game.fovDegrees < 179.0f && gameAspect > 0.01f) {
                    float tanHalf = std::tan(0.5f * game.fovDegrees * DegToRad) / gameAspect; // vertical, over the viewport
                    // Under the game's own 3D: the Steam version spans its angle over the whole picture's
                    // width and takes the vertical one from the picture's shape (measured against its
                    // frames), not from its 320 x 240 viewport.
                    if (gameHosted) tanHalf = std::tan(0.5f * game.fovDegrees * DegToRad) / cameraAspect;
                    flyCamera.fovDeg = 2.0f * std::atan(tanHalf) / DegToRad;
                }
            }
        } else if (cameraMode == CameraMode::Game) {
            setCamera(CameraMode::Free); // no race nor menu any more: free fly from where it was
            leftGameCamera = true;
        }

        FrameConstants fc{};
        flyCamera.fill(fc, cameraAspect);
        if (flight.file.is_open()) {
            if (swe1rModel != flight.track || swe1rPod != flight.pod) {
                toggleFlight(); // (another track: this one's ends)
            } else {
                const Vec3 e = flyCamera.eye, l = flyCamera.forward();
                char at[200];
                std::snprintf(at, sizeof(at), "at %.5f %.4f %.4f %.4f %.6f %.6f %.6f %.3f\n", flight.seconds, e.x, e.y, e.z, l.x, l.y, l.z,
                              flyCamera.fovDeg);
                flight.file << at;
                flight.seconds += dt;
            }
        }
        if (swe1rModel != lookModel) {
            lookModel = swe1rModel;
            if (swe1rModel >= 0) {
                applyLook(swe1rModel);
                settingsChanged = true;
            }
        }
        if (lookFreshlyApplied) {
            lookFreshlyApplied = false;
            settingsChanged = true;
        }
        // Sky: the sun drives the scattering; the NEE light is the sun by day and the moon
        // at night. Both irradiances are above the atmosphere; sky.slang applies it.
        Vec3 sun = sunDirection(timeOfDay);
        Vec3 sunTint{1.0f, 1.0f, 1.0f};
        if (swe1rModel >= 0 && gameSky && sunFromGame && !swe1rSuns.empty()) {
            // The game's sun: a fixed direction (game space, Z up -> Y up) and its colour.
            const swe1r::GameSun& gs = swe1rSuns[0];
            sun = normalize(Vec3{gs.direction[0], gs.direction[2], -gs.direction[1]});
            sunTint = Vec3{gs.rgba[0] / 255.0f, gs.rgba[1] / 255.0f, gs.rgba[2] / 255.0f}; // (its alpha only blends the sprite)
        } else if (swe1rModel >= 0 && gameSky && sunFromSky && renderer.meshHasSky() && meshScene.skyBrightestContrast > 1.1f) {
            // Under the track's own sky: the time of day's elevation, from where that sky is
            // brightest, so the sun's shadows fall the way its light seems to come from.
            float horizontal = std::sqrt(std::max(1.0f - sun.y * sun.y, 0.0f));
            float bx = meshScene.skyBrightest[0], bz = meshScene.skyBrightest[2];
            float b = std::max(std::sqrt(bx * bx + bz * bz), 1e-6f);
            sun = {bx / b * horizontal, sun.y, bz / b * horizontal};
        }
        bool moonLight = sun.y < -0.05f;
        store(fc.sunDir, moonLight ? sun * -1.0f : sun, std::cos(0.6f * DegToRad));
        // Inside the game: its own sun sprites, not our disks (unless ours replace them; none in photo mode).
        fc.sunLook[0] = gameHosted && !photo && !ownSun ? 1.0f : 0.0f;
        if (fogOn && swe1rModel >= 0) {
            // Scene units: the track loaded at sourceScale per game unit. Visibility: optical depth 3.
            const float scale = std::max(meshScene.sourceScale, 1e-6f);
            auto linear = [](float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); };
            fc.fog[0] = linear(fogColour[0]);
            fc.fog[1] = linear(fogColour[1]);
            fc.fog[2] = linear(fogColour[2]);
            fc.fog[3] = 3.0f / std::max(fogVisibility * scale, 1e-3f);
            fc.fogShape[0] = 1.0f / std::max(fogThickness * scale, 1e-3f);
            fc.fogShape[1] = meshMin[1];
            fc.fogShape[2] = fogSun;
            fc.fogShape[3] = fogForward;
            for (int c = 0; c < 3; ++c) fc.fogGlow[c] = fc.fog[c] * fogGlow;
        }
        store(fc.sun2Dir, Vec3{0.0f, 1.0f, 0.0f}, 1.0f);
        store(fc.sun2Color, Vec3{0.0f, 0.0f, 0.0f}, 0.0f);
        if (swe1rModel >= 0 && gameSky && sunFromGame && secondSun && swe1rSuns.size() > 1) {
            // The game's second sun: the same light as the first, in its colour, and by default
            // as much weaker as its sprite is smaller (by area). Light samples pick between the
            // two by brightness.
            const swe1r::GameSun& a = swe1rSuns[0];
            const swe1r::GameSun& b = swe1rSuns[1];
            Vec3 dir = normalize(Vec3{b.direction[0], b.direction[2], -b.direction[1]});
            float strength = secondSunStrength >= 0.0f ? secondSunStrength : (b.size * b.size) / (a.size * a.size);
            Vec3 relative{strength * b.rgba[0] / std::max<float>(a.rgba[0], 1.0f),
                          strength * b.rgba[1] / std::max<float>(a.rgba[1], 1.0f),
                          strength * b.rgba[2] / std::max<float>(a.rgba[2], 1.0f)};
            float l1 = 0.2126f * a.rgba[0] + 0.7152f * a.rgba[1] + 0.0722f * a.rgba[2];
            float l2 = 0.2126f * relative.x * a.rgba[0] + 0.7152f * relative.y * a.rgba[1] + 0.0722f * relative.z * a.rgba[2];
            if (l2 > 0.0f) {
                store(fc.sun2Dir, dir, std::cos(0.6f * DegToRad));
                store(fc.sun2Color, relative, std::clamp(l2 / (l1 + l2), 0.05f, 0.95f));
            }
        }
        Vec3 lightIrradiance = moonLight ? MoonIrradiance : SolarIrradiance;
        lightIrradiance = Vec3{lightIrradiance.x * sunTint.x, lightIrradiance.y * sunTint.y, lightIrradiance.z * sunTint.z};
        {
            // Towards the factor that puts the scene's mean at mid grey: quickly when it gets
            // brighter, slowly when it gets darker, as eyes do.
            float logAverage = 0.0f;
            float target = 1.0f;
            if (eyeAdaptation && renderer.sceneLuminance(logAverage)) {
                target = std::clamp(adaptation * 0.18f / std::exp(logAverage), 0.5f, adaptationMax);
            }
            const float speed = target < adaptation ? 3.0f : 0.8f;
            // In a tunnel with the headlights on, opened no further than it was on the way in (nor than x1): else the black far end of a tunnel would
            // open it all the way (the road at the camera burnt out, the light outside blinding).
            if (lampOn < 0.05f || renderer.openAround() > 0.05f) lampHeld = 0.0f;
            else if (lampHeld == 0.0f && renderer.openAround() < 0.02f) lampHeld = std::max(adaptation, 1.0f);
            if (lampHeld > 0.0f) target = std::min(target, lampHeld);
            const float blend = 1.0f - std::exp(-std::min(dt, 0.25f) * speed);
            adaptation = std::exp(std::log(adaptation) + (std::log(target) - std::log(adaptation)) * blend);
        }
        store(fc.sunColor, lightIrradiance, exposure * adaptedExposure(sun.y) * adaptation);
        store(fc.sky, sun, animationTime);
        store(fc.skyParams, SolarIrradiance, cloudCoverage);
        fc.clouds[0] = 1.0f / std::max(cloudSize, 1.0f);
        fc.clouds[1] = windDrift[0];
        fc.clouds[2] = windDrift[1];
        fc.clouds[3] = cloudShadowStrength;
        fc.meshLook[0] = meshTint;
        fc.fogGlow[3] = vertexHue;
        fc.meshLook[1] = meshAlbedo;
        fc.meshLook[2] = gameSky ? gameSkyBrightness : -1.0f; // (-1: the physical sky; 0: the track's, black)
        fc.meshLook[3] = gameSkySun;
        for (int i = 0; i < 12; ++i) {
            for (int k = 0; k < 4; ++k) fc.skyPieces[i][k] = 0.0f;
            fc.skyPieces[i][i % 3] = 1.0f; // (at rest)
        }
        if ((swe1rModel >= 0 || menuScene) && meshScene.animated()) {
            if (meshAnimate) meshAnimTime += clockDt;
            // The game's own track: its moving parts where it draws them (the transforms it adds
            // their groups with), kept while it does not (it culls them), else their keys.
            const bool gameTrack = followingRace && !menuScene && gameLink.live() && swe1rModel == gameTrackModel;
            if (gameTrack) {
                const Swe1rBridge& game = gameLink.state();
                gameNodes.resize(meshScene.animatedNodes.size());
                const float* skyAnchor = nullptr;
                std::array<const float*, MeshSkyPieces> skyNow{};
                for (uint32_t i = 0; i < std::min<uint32_t>(game.trackGroupCount, SWE1R_BRIDGE_MAX_TRACK_GROUPS); ++i) {
                    const Swe1rBridgeTrackGroup& g = game.trackGroups[i];
                    auto found = meshScene.gameGroups.find(g.node);
                    if (found != meshScene.gameGroups.end() && size_t(found->second.animated) < gameNodes.size()) {
                        MeshNodePlace& place = gameNodes[size_t(found->second.animated)];
                        place.known = true;
                        place.world = meshScene.gameNodeWorld(found->second, g.transform);
                    }
                    if (g.node == meshScene.skyAnchorNode) skyAnchor = g.transform;
                    for (size_t p = 0; p < meshScene.skyPieces.size(); ++p)
                        if (g.node == meshScene.skyPieces[p].node) skyNow[p] = g.transform;
                }
                for (size_t p = 0; p < meshScene.skyPieces.size(); ++p) {
                    if (!skyAnchor || !skyNow[p]) continue;
                    const std::array<float, 12> m = meshScene.skyPieceMotion(p, skyNow[p], skyAnchor);
                    for (int r = 0; r < 3; ++r)
                        for (int k = 0; k < 4; ++k) fc.skyPieces[p * 3 + size_t(r)][k] = m[size_t(r * 4 + k)];
                }
            }
            meshScene.animate(meshAnimTime, meshTransforms, gameTrack ? &gameNodes : nullptr);
            if (gameTrack && !meshScene.removableNodes.empty()) {
                // The track's pieces the game has taken away (a rock broken, a shortcut opened): put
                // away, with what moves with them (parents come before their children).
                const Swe1rBridge& game = gameLink.state();
                std::vector<char> gone(meshScene.animatedNodes.size(), 0);
                for (uint32_t i = 0; i < std::min<uint32_t>(game.removedNodeCount, SWE1R_BRIDGE_MAX_REMOVED); ++i) {
                    const auto found = meshScene.removableNodes.find(game.removedNodes[i]);
                    if (found != meshScene.removableNodes.end() && found->second < gone.size()) gone[found->second] = 1;
                }
                for (size_t i = 0; i < gone.size(); ++i) {
                    const int parent = meshScene.animatedNodes[i].parent;
                    if (parent >= 0 && size_t(parent) < i && gone[size_t(parent)]) gone[i] = 1;
                    const uint32_t group = meshScene.animatedNodes[i].group;
                    if (gone[i] && group < meshTransforms.size()) meshTransforms[group] = {0, 0, 0, 0, 0, 0, 0, -1e6f, 0, 0, 0, 0};
                }
            }
            // The game's pods: each part where the game has it this frame (its part matrices are
            // world transforms); the far body only when the game shows it, nothing for a pod gone.
            const Swe1rBridge& game = gameLink.state();
            const bool livePods = followGame && gameLink.live() && game.racing;
            // a, then b (rows A, B, C, T: p' = p a b).
            auto compose = [](const std::array<float, 12>& a, const std::array<float, 12>& b) {
                std::array<float, 12> r{};
                for (int row = 0; row < 4; ++row)
                    for (int c = 0; c < 3; ++c)
                        r[size_t(row * 3 + c)] = a[size_t(row * 3)] * b[size_t(c)] + a[size_t(row * 3 + 1)] * b[size_t(3 + c)] +
                                                 a[size_t(row * 3 + 2)] * b[size_t(6 + c)] + (row == 3 ? b[size_t(9 + c)] : 0.0f);
                return r;
            };
            podHeadlights.clear();
            // The local player's pod (older recordings do not say: the one nearest the camera).
            int headlightPod = -1;
            if (livePods) {
                float nearest = 1e30f;
                for (uint32_t i = 0; i < std::min<uint32_t>(game.podCount, SWE1R_BRIDGE_MAX_PODS); ++i) {
                    if (!(game.pods[i].flags & SWE1R_BRIDGE_POD_PARTS_SET)) continue;
                    const float* t = game.pods[i].transform;
                    const float d = (game.pods[i].flags & SWE1R_BRIDGE_POD_LOCAL) ? -1.0f
                                    : std::hypot(t[12] - game.camera[12], t[13] - game.camera[13], t[14] - game.camera[14]);
                    if (d < nearest) nearest = d, headlightPod = int(i);
                }
            }
            headlightRace = headlightPod >= 0;
            // Each pod's parts placed so far this frame (source space), by header slot.
            std::map<std::pair<int, int>, std::array<float, 12>> partWorld;
            // The game's other mesh groups: this frame's copies of each, in the game's order.
            std::map<std::pair<int, uint32_t>, std::vector<const float*>> genericPlaces;
            struct KeptCopy { bool used = false; float at[3] = {}, step[3] = {}; };
            struct KeptCopies { uint32_t frame = 0; std::vector<int> slots; std::vector<KeptCopy> copies; }; // slots: of each in the list
            static std::map<std::pair<int, uint32_t>, KeptCopies> keptCopies;
            // How many copies of each the scene shown now has (fewer than asked for, until it is made again).
            std::map<std::pair<int, uint32_t>, size_t> sceneCopies;
            for (const MeshPlacedGroup& g : meshScene.placedGroups)
                if (g.genericModel >= 0 && mostCopies.count(g.genericModel) && !isRacerModel(g.genericModel)) {
                    size_t& have = sceneCopies[{g.genericModel, g.genericNode}];
                    have = std::max(have, size_t(g.genericCopy) + 1);
                }
            auto keepCopies = [&](const std::pair<int, uint32_t>& key, std::vector<const float*>& places, uint32_t frame) {
                KeptCopies& kept = keptCopies[key];
                if (kept.frame != frame || kept.slots.size() != places.size()) {
                    const bool next = frame - kept.frame <= 4u; // (else long ago: all anew)
                    if (!next) kept.copies.clear();
                    kept.frame = frame;
                    kept.slots.assign(places.size(), -1);
                    // The nearest pairs first: where each is, where each was with its last step.
                    std::vector<std::tuple<float, size_t, size_t>> pairs;
                    for (size_t i = 0; i < places.size(); ++i)
                        for (size_t k = 0; k < kept.copies.size(); ++k) {
                            const KeptCopy& c = kept.copies[k];
                            if (!c.used) continue;
                            float d2 = 0.0f;
                            for (int a = 0; a < 3; ++a) d2 += std::pow(places[i][9 + a] - c.at[a] - c.step[a], 2.0f);
                            if (d2 < 20.0f * 20.0f) pairs.push_back({d2, i, k});
                        }
                    std::sort(pairs.begin(), pairs.end());
                    std::vector<char> taken(kept.copies.size(), 0);
                    for (const auto& [d2, i, k] : pairs)
                        if (kept.slots[i] < 0 && !taken[k]) kept.slots[i] = int(k), taken[k] = 1;
                    // One kept as a copy the scene has not: on to a free one it has (else it is not seen at all).
                    const size_t have = std::min(sceneCopies.count(key) ? sceneCopies[key] : 0, taken.size());
                    for (int& slot : kept.slots) {
                        if (slot < int(have)) continue;
                        const size_t k = size_t(std::find(taken.begin(), taken.begin() + ptrdiff_t(have), 0) - taken.begin());
                        if (k == have) break;
                        kept.copies[k] = kept.copies[size_t(slot)];
                        taken[size_t(slot)] = 0, taken[k] = 1;
                        slot = int(k);
                    }
                    std::vector<char> free(taken.size(), 0); // (new ones: a copy not drawn the last time, if there is one)
                    for (size_t k = 0; k < taken.size(); ++k) free[k] = !taken[k] && !kept.copies[k].used;
                    for (size_t k = 0; k < taken.size(); ++k) kept.copies[k].used = taken[k];
                    for (size_t i = 0; i < places.size(); ++i) {
                        const bool fresh = kept.slots[i] < 0;
                        if (fresh) {
                            size_t k = 0;
                            while (k < free.size() && !free[k]) ++k;
                            if (k == free.size() && k >= size_t(std::max(genericGroups[key], 1)))
                                for (k = 0; k < kept.copies.size() && kept.copies[k].used;) ++k; // (no more made: one that just ended)
                            if (k >= kept.copies.size()) k = kept.copies.size(), kept.copies.push_back({}), free.push_back(0);
                            free[k] = 0;
                            kept.slots[i] = int(k);
                        }
                        KeptCopy& c = kept.copies[size_t(kept.slots[i])];
                        for (int a = 0; a < 3; ++a) c.step[a] = fresh ? 0.0f : places[i][9 + a] - c.at[a], c.at[a] = places[i][9 + a];
                        c.used = true;
                    }
                }
                std::vector<const float*> bySlot(kept.copies.size(), nullptr);
                for (size_t i = 0; i < places.size(); ++i) bySlot[size_t(kept.slots[i])] = places[i];
                places.swap(bySlot);
            };
            if (followGame && gameLink.live()) {
                uint32_t listedCount = 0;
                const Swe1rBridgeInstance* listedGroups = listed(game, listedCount); // (see listedKept)
                CharacterCopies characters;
                for (uint32_t i = 0; i < listedCount; ++i) {
                    const Swe1rBridgeInstance& in = listedGroups[i];
                    auto& places = genericPlaces[{in.model, in.node}];
                    const size_t copy = isCharacter(in.model) ? characters.of(in.model, in.node) : places.size();
                    if (places.size() <= copy) places.resize(copy + 1, nullptr);
                    places[copy] = in.transform;
                }
                // The effects' copies (fire, smoke, debris) come and go in the middle of the game's list: each kept the
                // same copy here for as long as it lasts, by where it was going (nullptr: a copy not drawn now). By its place
                // in the list, one gone made every later one the next one's: a frame of wrong motion each time, a flicker.
                for (auto& [key, places] : genericPlaces)
                    if (mostCopies.count(key.first) && !isCharacter(key.first) && !isRacerModel(key.first)) keepCopies(key, places, game.frame);
            }
            // The engines' fire and smoke puffs, the rocks' shards: each copy's own material as the game has it now, one a
            // copy, in its list's order (as its copies' places): its colour and opacity (fire bright, a damaged engine's
            // trail near black, an explosion's dust light), its texture's scroll. Then in the order its copies are kept
            // in here (keepCopies), so that each stays with its own as others come and go.
            struct CopyLook { uint32_t tint = 1u; float grey = 0.0f; int16_t uv[2] = {0, 0}; };
            std::map<int, std::vector<CopyLook>> copyLooks; // by model
            if (followGame && gameLink.live())
                for (uint32_t i = 0; i < std::min<uint32_t>(game.materialCount, SWE1R_BRIDGE_MAX_MATERIALS); ++i) {
                    const auto& gm = game.materials[i];
                    if (gm.model != swe1r::EngineFireModel && gm.model != swe1r::RockShardModel) continue;
                    const uint8_t* c = gm.color;
                    const uint32_t tint = uint32_t(c[0]) | uint32_t(c[1]) << 8 | uint32_t(c[2]) << 16 | uint32_t(c[3]) << 24;
                    copyLooks[gm.model].push_back({tint ? tint : 1u, float(std::max({c[0], c[1], c[2]})) / 255.0f, {gm.uv[0], gm.uv[1]}}); // (0: fully transparent black)
                }
            for (auto& [model, copies] : copyLooks)
                for (const auto& [key, kept] : keptCopies) { // (the one mesh group of each)
                    if (key.first != model || !genericPlaces.count(key) || kept.slots.size() != copies.size()) continue;
                    std::vector<CopyLook> bySlot(kept.copies.size());
                    for (size_t i = 0; i < kept.slots.size(); ++i) bySlot[size_t(kept.slots[i])] = copies[i];
                    copies.swap(bySlot);
                    break;
                }
            std::map<uint32_t, float> cableBends; // a pod's cable group -> the game's bend for it now
            // The racers the game shows only as their far body (the other racers, always): their pod assembled
            // whole instead (detailed, as in the hangar), on the pod where it is.
            std::map<int, int> podOfFarModel; // a racer's far body model -> its pod
            std::vector<char> podAssembled(SWE1R_BRIDGE_MAX_PODS, 0);
            if (livePods) {
                std::set<int> hasAssembled;
                for (const MeshPlacedGroup& g : meshScene.placedGroups)
                    if (g.part == swe1r::AssembledPodPart) hasAssembled.insert(g.object);
                for (uint32_t pi = 0; pi < std::min<uint32_t>(game.podCount, SWE1R_BRIDGE_MAX_PODS); ++pi)
                    for (const swe1r::RacerInfo& r : swe1rRacers)
                        if (r.podModel == game.pods[pi].podModel && r.farModel >= 0 && hasAssembled.count(int(pi))) podOfFarModel[r.farModel] = int(pi);
                for (const auto& [key, places] : genericPlaces) {
                    const auto found = podOfFarModel.find(key.first);
                    if (found != podOfFarModel.end() && !places.empty()) podAssembled[size_t(found->second)] = 1;
                }
            }
            auto scrollTo = [](MeshMaterial& m, const int16_t* uv) { // (the game's units: 4 a texel)
                m.uvOffset[0] = float(uv[0]) / float(std::max(m.width, 1u) * 4);
                m.uvOffset[1] = float(uv[1]) / float(std::max(m.height, 1u) * 4);
            };
            for (const MeshPlacedGroup& g : meshScene.placedGroups) {
                std::array<float, 12>& out = meshTransforms[g.group];
                out = {0, 0, 0, 0, 0, 0, 0, -1e6f, 0, 0, 0, 0}; // collapsed far below: not there (unless placed below)
                if (g.part == swe1r::AssembledPodPart) {
                    // A pod assembled whole: on its pod (its transform: rows x, y forward, z up, its place) while the
                    // game shows only its far body.
                    if (!livePods || g.object < 0 || g.object >= int(std::min<uint32_t>(game.podCount, SWE1R_BRIDGE_MAX_PODS)) ||
                        !podAssembled[size_t(g.object)])
                        continue;
                    const float* t = game.pods[g.object].transform;
                    out = meshScene.groupTransform({t[0], t[1], t[2], t[4], t[5], t[6], t[8], t[9], t[10], t[12], t[13], t[14]});
                    continue;
                }
                if (const auto farBody = podOfFarModel.find(g.genericModel);
                    g.genericModel >= 0 && farBody != podOfFarModel.end() && podAssembled[size_t(farBody->second)])
                    continue; // (its far body: the pod assembled whole instead, its own binder with it)
                if (g.genericModel >= 0 && viewModel >= 0 && !gameLink.live()) {
                    auto rest = viewModelRest.find(g.genericNode); // (a model alone: at rest)
                    if (rest != viewModelRest.end()) out = meshScene.groupTransform(rest->second);
                    continue;
                }
                if (g.genericModel >= 0) {
                    auto places = genericPlaces.find({g.genericModel, g.genericNode});
                    if (places == genericPlaces.end() || size_t(g.genericCopy) >= places->second.size() || !places->second[size_t(g.genericCopy)]) continue;
                    std::array<float, 12> w;
                    std::copy(places->second[size_t(g.genericCopy)], places->second[size_t(g.genericCopy)] + 12, w.begin());
                    out = meshScene.groupTransform(w);
                    if (g.cableSlot >= 0 && livePods) {
                        // A pod's cable, as the game bends it (0x481c30) for the pod whose cable is
                        // there (its part 10 + slot): 0.3, more in a turn (its turn rate one way:
                        // the left and right cables flare in turns to opposite sides), up to 1;
                        // less with the camera's distance, straight from about 47.
                        for (uint32_t p = 0; p < std::min<uint32_t>(game.podCount, SWE1R_BRIDGE_MAX_PODS); ++p) {
                            const Swe1rBridgePod& pod = game.pods[p];
                            const float* e = pod.parts[10 + g.cableSlot];
                            if (!(pod.flags & SWE1R_BRIDGE_POD_PARTS_SET) || std::fabs(e[12] - w[9]) + std::fabs(e[13] - w[10]) + std::fabs(e[14] - w[11]) > 0.01f)
                                continue;
                            const float distance = float(pod.flags >> 8) / 50.0f, falloff = 1.0f - distance * distance;
                            const float turn = game.podTurnRates[p] * (g.cableSlot % 2 ? 0.03f : -0.03f);
                            cableBends[g.group] = falloff < 0.1f ? 0.0f : falloff * (turn > 1.0f ? std::min(turn * 0.3f, 1.0f) : 0.3f);
                            break;
                        }
                    }
                    if (g.genericModel == swe1r::EngineFireModel) {
                        // Its copy's grey and opacity (see copyLooks), the texture darkened as the game does.
                        // The texture also glows here, which the game's does not: the glow only for fire,
                        // the copy bright (the glow as the grey's fourth power, the tint's included) and opaque
                        // (as its opacity squared: a faint copy is smoke), whatever its size (a crash's
                        // fireball is large and bright, then fades and darkens).
                        const size_t mat = size_t(g.material);
                        if (g.material >= 0 && mat < meshScene.materials.size() && size_t(g.genericCopy) < copyLooks[g.genericModel].size()) {
                            MeshMaterial& mm = meshScene.materials[mat];
                            if (fireGlow.size() < meshScene.materials.size()) fireGlow.resize(meshScene.materials.size(), {-1.0f, -1.0f, -1.0f, -1.0f});
                            if (fireGlow[mat][0] < 0.0f || mm.emission != fireGlow[mat][2] || mm.emissionAverage != fireGlow[mat][3])
                                fireGlow[mat] = {mm.emission, mm.emissionAverage, -1.0f, -1.0f}; // (first seen, or edited)
                            const CopyLook& own = copyLooks[g.genericModel][size_t(g.genericCopy)];
                            const uint32_t tint = own.tint;
                            const float grey = own.grey;
                            scrollTo(mm, own.uv);
                            const float opacity = float(tint >> 24) / 255.0f;
                            const float glow = grey * grey * grey * opacity * opacity;
                            mm.tint = tint;
                            mm.emission = fireGlow[mat][0] * glow;
                            mm.emissionAverage = fireGlow[mat][1] * glow;
                            fireGlow[mat][2] = mm.emission;
                            fireGlow[mat][3] = mm.emissionAverage;
                        }
                    } else if (g.genericModel == swe1r::RockShardModel) {
                        // Its copy's opacity (they fade away) and scroll.
                        const auto& looks = copyLooks[g.genericModel];
                        if (g.material >= 0 && size_t(g.material) < meshScene.materials.size() && size_t(g.genericCopy) < looks.size()) {
                            MeshMaterial& mm = meshScene.materials[size_t(g.material)];
                            const CopyLook& own = looks[size_t(g.genericCopy)];
                            mm.tint = 0x00FFFFFFu | (own.tint & 0xFF000000u);
                            scrollTo(mm, own.uv);
                        }
                    } else if (g.material >= 0 && size_t(g.material) < meshScene.materials.size()) {
                        // A pod's exhaust smoke: the scroll and colour the game gives the nearest
                        // pod's exhaust (67 right, 68 left) there (dark when it overheats).
                        float best = 1e30f;
                        int bestPod = -1, bestSide = 0;
                        for (uint32_t p = 0; p < std::min<uint32_t>(game.podCount, SWE1R_BRIDGE_MAX_PODS); ++p)
                            for (int side = 0; side < 2; ++side) {
                                const float* e = game.pods[p].parts[67 + side];
                                const float d = (e[12] - w[9]) * (e[12] - w[9]) + (e[13] - w[10]) * (e[13] - w[10]) +
                                                (e[14] - w[11]) * (e[14] - w[11]);
                                if (d < best) best = d, bestPod = int(p), bestSide = side;
                            }
                        if (bestPod >= 0) {
                            const Swe1rBridgePod& pod = game.pods[bestPod];
                            MeshMaterial& sm = meshScene.materials[size_t(g.material)];
                            sm.uvOffset[0] = float(pod.smokeUv[bestSide][0]) / float(std::max(sm.width, 1u) * 4);
                            sm.uvOffset[1] = float(pod.smokeUv[bestSide][1]) / float(std::max(sm.height, 1u) * 4);
                            const uint8_t* c = pod.smokeColor[bestSide];
                            sm.tint = uint32_t(c[0]) | uint32_t(c[1]) << 8 | uint32_t(c[2]) << 16 | uint32_t(c[3]) << 24;
                            if (sm.tint == 0) sm.tint = 1;
                        }
                    }
                    continue;
                }
                if (!livePods || g.object >= int(std::min<uint32_t>(game.podCount, SWE1R_BRIDGE_MAX_PODS))) continue;
                const Swe1rBridgePod& pod = game.pods[g.object];
                if (g.parentPart >= 0) {
                    // Inside another part: its own (local) matrix, the fixed chain, the parent.
                    auto parent = partWorld.find({g.object, g.parentPart});
                    if (parent == partWorld.end()) continue; // the parent is not there
                    const float* m = pod.parts[g.part];
                    std::array<float, 12> local = {m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10], m[12], m[13], m[14]};
                    float basis = 0.0f;
                    for (int k = 0; k < 9; ++k) basis += std::fabs(local[size_t(k)]);
                    if (basis < 1e-6f) local = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
                    std::array<float, 12> w = compose(compose(local, g.above), parent->second);
                    partWorld[{g.object, g.part}] = w;
                    out = meshScene.groupTransform(w);
                    continue;
                }
                bool distant = !(pod.flags & SWE1R_BRIDGE_POD_PARTS_SET) || (pod.flags >> 8) >= 101;
                if ((g.part == 74) != distant) continue;
                if ((g.part == 69 || g.part == 70) && !podSmoke) continue;
                if (g.material >= 0 && size_t(g.material) < meshScene.materials.size()) {
                    // The smoke's material as the game animates it: scroll and colour.
                    const int side = g.part - 69;
                    MeshMaterial& sm = meshScene.materials[size_t(g.material)];
                    // The game's scroll wraps at 4 units a texel (its texture's +4/+6): one wrap
                    // is the texture's width.
                    sm.uvOffset[0] = float(pod.smokeUv[side][0]) / float(std::max(sm.width, 1u) * 4);
                    sm.uvOffset[1] = float(pod.smokeUv[side][1]) / float(std::max(sm.height, 1u) * 4);
                    const uint8_t* c = pod.smokeColor[side];
                    sm.tint = uint32_t(c[0]) | uint32_t(c[1]) << 8 | uint32_t(c[2]) << 16 | uint32_t(c[3]) << 24;
                    if (sm.tint == 0) sm.tint = 1; // fully transparent black, not "no tint"
                }
                auto affine = [](const float* m) {
                    return std::array<float, 12>{m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10], m[12], m[13], m[14]};
                };
                std::array<float, 12> w = affine(pod.parts[g.part]);
                if (g.part == 69 || g.part == 70) {
                    // An engine fire: its size (69, 70) inside the exhaust's placement (67, 68),
                    // turned about the flame's own axis to face the camera (a billboard).
                    std::array<float, 12> exhaust = affine(pod.parts[g.part - 2]), m{};
                    for (int r = 0; r < 4; ++r)
                        for (int c = 0; c < 3; ++c)
                            m[size_t(r * 3 + c)] = (r < 3 ? 0.0f : exhaust[size_t(9 + c)]) +
                                                   w[size_t(r * 3 + 0)] * exhaust[size_t(c)] + w[size_t(r * 3 + 1)] * exhaust[size_t(3 + c)] +
                                                   w[size_t(r * 3 + 2)] * exhaust[size_t(6 + c)];
                    auto len = [&](int row) { return std::sqrt(m[size_t(row * 3)] * m[size_t(row * 3)] + m[size_t(row * 3 + 1)] * m[size_t(row * 3 + 1)] + m[size_t(row * 3 + 2)] * m[size_t(row * 3 + 2)]); };
                    float sx = len(0), sy = len(1), sz = len(2);
                    if (sz > 1e-6f) {
                        Vec3 axis{m[6] / sz, m[7] / sz, m[8] / sz};
                        Vec3 toCamera{game.camera[12] - m[9], game.camera[13] - m[10], game.camera[14] - m[11]};
                        Vec3 side = cross(axis, toCamera);
                        if (length(side) > 1e-6f) {
                            side = normalize(side);
                            Vec3 facing = cross(side, axis);
                            m[0] = side.x * sx, m[1] = side.y * sx, m[2] = side.z * sx;
                            m[3] = facing.x * sy, m[4] = facing.y * sy, m[5] = facing.z * sy;
                        }
                    }
                    w = m;
                }
                float basis = 0.0f;
                for (int k = 0; k < 9; ++k) basis += std::fabs(w[size_t(k)]);
                if (basis < 1e-6f) continue; // never placed (a part this pod does not use)
                partWorld[{g.object, g.part}] = w;
                out = meshScene.groupTransform(w);
            }
            // Its headlights: just ahead of each engine, where the game has it (its parts' matrices are world transforms),
            // shining the way it points, a little down; a pod without engines of its own: one, ahead of all of it.
            if (headlightPod >= 0) {
                const Swe1rBridgePod& pod = game.pods[headlightPod];
                static int nosesOf = -1;
                static std::array<swe1r::PodNose, 3> noses;
                if (pod.podModel != nosesOf) {
                    nosesOf = pod.podModel;
                    noses = {};
                    for (const swe1r::RacerInfo& r : swe1rRacers)
                        if (r.podModel == pod.podModel) noses = swe1r::podNoses(swe1rDir, r);
                }
                auto headlightOn = [&](const swe1r::PodNose& nose, const float* m) {
                    if (!nose.valid || std::fabs(m[4]) + std::fabs(m[5]) + std::fabs(m[6]) < 1e-6f) return;
                    const float ahead = 1.0f / std::sqrt(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]); // (one game unit along +y)
                    float a[3], b[3], sa[3], sb[3];
                    for (int c = 0; c < 3; ++c) {
                        a[c] = m[c] * nose.at[0] + m[4 + c] * (nose.at[1] + 0.5f * ahead) + m[8 + c] * nose.at[2] + m[12 + c];
                        b[c] = a[c] + m[4 + c] * ahead;
                    }
                    levellights::toScene(meshScene, a, sa);
                    levellights::toScene(meshScene, b, sb);
                    const Vec3 dir = normalize(Vec3{sb[0] - sa[0], sb[1] - sa[1], sb[2] - sa[2]});
                    podHeadlights.push_back({Vec3{sa[0], sa[1], sa[2]}, normalize(Vec3{dir.x, dir.y - 0.05f, dir.z})});
                };
                // Only on what the game still draws: an engine torn off has none, nor has a pod that blew up (its parts'
                // matrices stay where it was). Seen from inside the pod (hidden from its own camera) it keeps them.
                bool drawn[3] = {false, false, false}; // the engines, any of it
                auto far2 = [](const float* a, const float* b) {
                    return (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]);
                };
                for (uint32_t i = 0; i < std::min<uint32_t>(game.instanceCount, SWE1R_BRIDGE_MAX_INSTANCES); ++i) {
                    const auto& in = game.instances[i];
                    if (in.model != pod.podModel) continue;
                    drawn[2] = true;
                    bool of[2];
                    for (int side = 0; side < 2; ++side)
                        of[side] = std::find(noses[side].nodes.begin(), noses[side].nodes.end(), in.node) != noses[side].nodes.end();
                    if (of[0] && of[1]) { // (the same group for both: the engine it is at)
                        const bool second = far2(in.transform + 9, pod.parts[2] + 12) < far2(in.transform + 9, pod.parts[1] + 12);
                        of[second ? 0 : 1] = false;
                    }
                    for (int side = 0; side < 2; ++side) drawn[side] = drawn[side] || of[side];
                }
                const float inside = 8.0f * 8.0f; // (game units; the chase camera is about 7 to 11 behind)
                const bool hidden = !drawn[2] && std::min({far2(game.camera + 12, pod.transform + 12), far2(game.camera + 12, pod.parts[1] + 12),
                                                           far2(game.camera + 12, pod.parts[2] + 12)}) < inside;
                if (drawn[0] || hidden) headlightOn(noses[0], pod.parts[1]);
                if (drawn[1] || hidden) headlightOn(noses[1], pod.parts[2]);
                if (!noses[0].valid && !noses[1].valid && (drawn[2] || hidden)) headlightOn(noses[2], pod.transform);
            }
            // The game's flipbooks: the frame it shows (its material's texture record now).
            for (MeshFlipbook& flip : meshScene.flipbooks) {
                if (flip.model < 0) continue;
                for (uint32_t i = 0; i < std::min<uint32_t>(game.materialCount, SWE1R_BRIDGE_MAX_MATERIALS); ++i) {
                    const auto& gm = game.materials[i];
                    if (gm.model != flip.model || gm.material != flip.fileMaterial) continue;
                    for (size_t k = 0; k < flip.frameRecords.size(); ++k)
                        if (flip.frameRecords[k] == gm.texture) flip.shown = int(k);
                    break;
                }
            }
            // The game's materials as it animates them: a material's scroll once it moves (from what
            // it was first seen with).
            for (uint32_t i = 0; i < std::min<uint32_t>(game.materialCount, SWE1R_BRIDGE_MAX_MATERIALS); ++i) {
                const auto& gm = game.materials[i];
                if (gm.material & SWE1R_BRIDGE_NODE_BY_MESH) {
                    // A mesh drawn with another model's material (a destroyed pod's debris, the pod's):
                    // its own material made that one's look (texture, maps, glow).
                    auto mesh = meshScene.gameMeshMaterials.find({gm.model, gm.material & ~SWE1R_BRIDGE_NODE_BY_MESH});
                    auto from = meshScene.gameMaterials.find({int(gm.uv[0]), gm.texture});
                    if (mesh != meshScene.gameMeshMaterials.end() && from != meshScene.gameMaterials.end() &&
                        mesh->second < meshScene.materials.size() && from->second < meshScene.materials.size())
                        meshScene.materials[mesh->second] = meshScene.materials[from->second];
                    continue;
                }
                if (gm.model == swe1r::EngineFireModel || gm.model == swe1r::RockShardModel) continue; // (each copy its own: copyLooks)
                auto found = meshScene.gameMaterials.find({gm.model, gm.material});
                if (found == meshScene.gameMaterials.end() || found->second >= meshScene.materials.size()) continue;
                auto [first, fresh] = materialFirstSeen.try_emplace({gm.model, gm.material}, std::array<int16_t, 2>{gm.uv[0], gm.uv[1]});
                if (!fresh && (first->second[0] != gm.uv[0] || first->second[1] != gm.uv[1])) materialScrolls.insert({gm.model, gm.material});
                if (materialScrolls.count({gm.model, gm.material})) {
                    MeshMaterial& mm = meshScene.materials[found->second];
                    mm.uvOffset[0] = float(gm.uv[0] - first->second[0]) / float(std::max(mm.width, 1u) * 4);
                    mm.uvOffset[1] = float(gm.uv[1] - first->second[1]) / float(std::max(mm.height, 1u) * 4);
                }
                // (Its colour is not applied: how the game's shading uses it is not known.)
            }
            // The characters' joints: each vertex where its bone is this frame (scene space; the
            // skinned group's own transform is the identity).
            if (meshScene.skinGroup && !meshScene.skin.empty() && meshScene.skinGroup < meshTransforms.size()) {
                meshTransforms[meshScene.skinGroup] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
                // The pods' cables: bent as the game bends them now (else as built).
                for (const MeshCable& c : meshScene.cables) {
                    const auto bend = cableBends.find(c.group);
                    const float a = bend != cableBends.end() ? bend->second : c.builtBend;
                    for (uint32_t k = 0; k < c.count && c.skinFirst + k < meshScene.skin.size(); ++k)
                        for (int i = 0; i < 3; ++i)
                            meshScene.skin[c.skinFirst + k].rest[i] = c.straight[k * 3 + i] + a * c.perBend[k * 3 + i];
                }
                for (const MeshSkinVertex& s : meshScene.skin) {
                    // Either of its mesh's groups put away (not drawn this frame): all of it with that one
                    // (else its triangles would stretch from where the other is to far below).
                    uint32_t g = s.group;
                    if (s.other < meshTransforms.size() && meshTransforms[s.other][7] < -1e5f) g = s.other;
                    const auto p = g < meshTransforms.size() ? MeshScene::place(meshTransforms[g], s.rest)
                                                             : std::array<float, 3>{s.rest[0], s.rest[1], s.rest[2]};
                    std::copy(p.begin(), p.end(), meshScene.vertices[s.vertex].position);
                    if (s.restSmooth && g < meshTransforms.size()) {
                        // Its smooth normal turned with it.
                        const float n[3] = {float(int8_t(s.restSmooth & 255u)), float(int8_t(s.restSmooth >> 8 & 255u)),
                                            float(int8_t(s.restSmooth >> 16 & 255u))};
                        const float zero[3] = {0.0f, 0.0f, 0.0f};
                        const auto a = MeshScene::place(meshTransforms[g], n), o = MeshScene::place(meshTransforms[g], zero);
                        meshScene.vertices[s.vertex].smooth = packSmooth(a[0] - o[0], a[1] - o[1], a[2] - o[2], s.restSmooth >> 24);
                    }
                }
                const uint32_t first = meshScene.skin.front().vertex;
                renderer.setMeshSkin(first, meshScene.skin.back().vertex + 1 - first, &meshScene.vertices[first]);
            }
            renderer.setMeshFrame(meshTransforms, meshScene.uvTracks.empty() && meshScene.placedGroups.empty() && meshScene.flipbooks.empty()
                                                      ? nullptr : &meshScene.materials);
            // The moving lights (the pods' fire): each glowing triangle where its group is now,
            // weighted by its area there; none for groups put away.
            if (!meshScene.placedGroups.empty()) {
                std::vector<uint32_t> pairs;
                std::vector<float> cdf;
                double total = 0.0;
                for (const MeshPlacedGroup& p : meshScene.placedGroups) {
                    const std::array<float, 12>& m = meshTransforms[p.group];
                    if (m[7] < -1e5f) continue; // put away
                    for (uint32_t t : meshScene.movingLights[p.group]) {
                        std::array<float, 3> c[3];
                        for (int k = 0; k < 3; ++k) c[k] = MeshScene::place(m, meshScene.vertices[meshScene.indices[t * 3 + uint32_t(k)]].position);
                        Vec3 e1{c[1][0] - c[0][0], c[1][1] - c[0][1], c[1][2] - c[0][2]}, e2{c[2][0] - c[0][0], c[2][1] - c[0][1], c[2][2] - c[0][2]};
                        float weight = 0.5f * length(cross(e1, e2)) * meshScene.materials[meshScene.triangleMaterials[t]].emissionAverage;
                        if (weight <= 0.0f || pairs.size() / 2 >= 4096) continue;
                        total += weight;
                        pairs.insert(pairs.end(), {t, p.group});
                        cdf.push_back(float(total));
                    }
                }
                std::vector<uint32_t> lights = pairs;
                for (float c : cdf) {
                    float f = float(c / std::max(total, 1e-30));
                    uint32_t bits;
                    std::memcpy(&bits, &f, sizeof(bits));
                    lights.push_back(bits);
                }
                renderer.setMeshMovingLights(lights, uint32_t(cdf.size()), float(total));
            }
        }
        fc.display[0] = displayHdr.paperWhiteNits;
        fc.display[1] = displayHdr.peakNits;
        fc.display[2] = pictureOut ? (pictureLink.hdr() ? 2.0f : 0.0f) : gpu.hdrActive ? 1.0f : 0.0f;
        if (pictureOut) pictureLink.setHdr(gameHdr, displayHdr.paperWhiteNits, displayHdr.peakNits);
        if (pictureOut) pictureLink.setVsync(vsync);
        if (pictureOut) pictureLink.setGamePace(pictureLink.flowing() ? gamePace : 0); // (never waiting for nothing)
        fc.time[0] = animationTime;
        fc.frame[1] = maxBounces;
        fc.flags[0] = renderer.rayReconstruction() ? 2u : (denoise ? 1u : 0u); // DENOISER_* in common.slang
        // Progressive accumulation (denoiser off) restarts when the view or a setting
        // changes; while only animation moves, it averages a rolling window instead.
        bool changed = settingsChanged || std::memcmp(fc.camPos, previous.camPos, sizeof(float) * 16) != 0;
        if (changed) accumulatedFrames = 0;
        bool animating = swe1rModel >= 0 || dayCycle || (windEnabled && windSpeed > 0.0f && cloudCoverage > 0.0f);
        fc.time[3] = animating ? AnimatedAccumulationFrames : 0.0f;
        fc.frame[0] = accumulatedFrames++;
        previous = fc;

        {
            // The comparison's wipe, as it goes now.
            if (wiping) {
                const double now = double(SDL_GetTicksNS()) * 1e-9, legTime = now - wipeStart;
                auto ease = [&](float t) {
                    t = std::clamp(t, 0.0f, 1.0f);
                    if (wipe.easing == 1) return t * t * (3.0f - 2.0f * t);
                    if (wipe.easing == 2) return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
                    return t;
                };
                const float t = float(legTime / std::max(wipe.seconds, 0.05f));
                pathTracedShare = wipeFrom + (wipeTo - wipeFrom) * ease(t);
                if (t >= 1.0f) {
                    pathTracedShare = wipeTo;
                    wiping = false;
                }
            }
            // The game's own picture with its camera, inside the game; else the classic one, EP1ReTraced's (the game's then all
            // EP1ReTraced's picture).
            gamePicture = pictureOut && cameraMode == CameraMode::Game && !photo;
            const float otherShare = (100.0f - pathTracedShare) / 100.0f;
            if (pictureOut) pictureLink.setGameSide(gamePicture ? otherShare : 0.0f, wipe.gameLeft, uint32_t(std::max(wipe.divider, 0)));
            const bool classicShown = !gamePicture && otherShare > 0.0f;
            const bool classicWanted = !gamePicture && recordBoth && (recorder.recording() || recordPending);
            fc.classic[0] = classicShown ? otherShare : 0.0f;
            fc.classic[1] = wipe.gameLeft ? 1.0f : 0.0f;
            fc.classic[2] = float(std::max(wipe.divider, 0));
            fc.classic[3] = float((classicShown ? 1 : 0) | (classicWanted ? 2 : 0));
            // Its fog: the game's as it draws now (inside the game, a replay's recording: the surface under the pod's),
            // else the track's own (the one most of its surfaces set, from its data).
            const Swe1rPicture* fogBlock = replaying ? &replay.block() : pictureOut ? pictureLink.block() : nullptr;
            uint32_t fogColour = meshScene.gameFogColour;
            float fogStart = meshScene.gameFogStart, fogEnd = meshScene.gameFogEnd;
            if (fogBlock && fogBlock->fogColor != 0 && fogBlock->fogEnd > fogBlock->fogStart) {
                fogColour = fogBlock->fogColor & 0xffffffu;
                fogStart = fogBlock->fogStart;
                fogEnd = fogBlock->fogEnd;
            }
            if (swe1rModel >= 0 && fogEnd > fogStart) {
                const float scale = std::max(meshScene.sourceScale, 1e-6f);
                fc.classicFog[0] = float((fogColour >> 16) & 255u) / 255.0f;
                fc.classicFog[1] = float((fogColour >> 8) & 255u) / 255.0f;
                fc.classicFog[2] = float(fogColour & 255u) / 255.0f;
                fc.classicFog[3] = 1.0f;
                fc.classicFogRange[0] = fogStart * scale;
                fc.classicFogRange[1] = fogEnd * scale;
            } else {
                fc.classicFog[3] = 0.0f;
            }
        }
        if (pictureOut && pictureLink.block()) {
            // Inside the game: its picture is the UI's screen, and the game's mouse and keys reach
            // the menu while it is open (F10 in the game).
            const Swe1rPicture& game = *pictureLink.block();
            // (at the game's first 3D scene, not over its intro videos: the menu open takes the keys that skip them)
            const Swe1rBridge& shown = gameLink.state();
            const bool scene3D = shown.racing || ((shown.viewports[1].flags & 1u) && shown.instanceCount > 0);
            if (menuDue && gameLink.live() && scene3D) {
                menuDue = false;
                if (!game.menuOpen) pictureLink.requestMenu(true);
            }
            menuOpen = game.menuOpen != 0;
            menuHeld = menuOpen && game.menuHeld != 0;
            const VkExtent2D picture = renderer.displayExtent();
            const ImVec2 size(float(picture.width), float(picture.height));
            ui.beginFrame(&size, [&](ImGuiIO& io) {
                io.MouseDrawCursor = false; // the Windows pointer over the game is the menu's
                if (!menuOpen) {
                    io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
                    gameKeysSeen = game.keyCount;
                    return;
                }
                io.AddMousePosEvent(float(game.cursor[0]), float(game.cursor[1]));
                for (int b = 0; b < 3; ++b) io.AddMouseButtonEvent(b, (game.buttons >> b) & 1u);
                if (game.wheel != gameWheelSeen) io.AddMouseWheelEvent(0.0f, float(game.wheel - gameWheelSeen) / 120.0f);
                gameWheelSeen = game.wheel;
                // Keys typed since the last frame (the ring holds the last SWE1R_PICTURE_KEYS).
                uint32_t count = game.keyCount;
                if (count - gameKeysSeen > SWE1R_PICTURE_KEYS) gameKeysSeen = count - SWE1R_PICTURE_KEYS;
                for (; gameKeysSeen != count; ++gameKeysSeen) {
                    const uint32_t e = game.keys[gameKeysSeen % SWE1R_PICTURE_KEYS];
                    if (e & SWE1R_KEY_CHAR) io.AddInputCharacterUTF16(ImWchar16(e & 0xffff));
                    else if (ImGuiKey key = imguiKeyOfVirtualKey(e & 0xffff); key != ImGuiKey_None) io.AddKeyEvent(key, (e & SWE1R_KEY_DOWN) != 0);
                }
            });
        } else {
            ui.beginFrame();
        }
        if (editLights && swe1rModel >= 0 && !levelLights.empty()) {
            // The track's lights' marks (editing them): each its colour, the selected one ringed, projected through the camera.
            ImDrawList* draw = ImGui::GetForegroundDrawList();
            const ImVec2 size = ImGui::GetIO().DisplaySize;
            auto dot3 = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
            for (size_t i = 0; i < levelLights.size(); ++i) {
                float p[3];
                levellights::toScene(meshScene, levelLights[i].position, p);
                const float v[3] = {p[0] - fc.camPos[0], p[1] - fc.camPos[1], p[2] - fc.camPos[2]};
                const float f2 = dot3(fc.camForward, fc.camForward), r2 = dot3(fc.camRight, fc.camRight), u2 = dot3(fc.camUp, fc.camUp);
                const float z = dot3(v, fc.camForward) / std::max(f2, 1e-9f);
                if (z <= 1e-3f || r2 <= 0.0f || u2 <= 0.0f) continue;
                const float x = dot3(v, fc.camRight) / r2 / z, y = dot3(v, fc.camUp) / u2 / z;
                const ImVec2 at((x * 0.5f + 0.5f) * size.x, (0.5f - y * 0.5f) * size.y);
                const LevelLight& l = levelLights[i];
                auto byte = [](float c) { return int(std::clamp(std::pow(std::clamp(c, 0.0f, 1.0f), 1.0f / 2.2f), 0.0f, 1.0f) * 255.0f); };
                const ImU32 colour = IM_COL32(byte(l.colour[0]), byte(l.colour[1]), byte(l.colour[2]), 255);
                const bool selected = lightSelection.count(int(i)) != 0;
                draw->AddCircleFilled(at, selected ? 9.0f : 7.0f, colour);
                draw->AddCircle(at, selected ? 9.0f : 7.0f, IM_COL32(0, 0, 0, 220), 0, 2.0f);
                if (selected) draw->AddCircle(at, 14.0f, IM_COL32(255, 255, 255, 230), 0, int(i) == selectedLight ? 3.0f : 1.5f);
                char label[8];
                std::snprintf(label, sizeof(label), "%zu", i + 1);
                draw->AddText(ImVec2(at.x + 11.0f, at.y - 8.0f), IM_COL32(255, 255, 255, 230), label);
            }
        }
        if (mouseLook) {
            // Crosshair: what a click picks.
            ImVec2 c(0.5f * ImGui::GetIO().DisplaySize.x, 0.5f * ImGui::GetIO().DisplaySize.y);
            ImDrawList* draw = ImGui::GetForegroundDrawList();
            for (ImU32 color : {IM_COL32(0, 0, 0, 160), IM_COL32(255, 255, 255, 220)}) {
                float w = color == IM_COL32(0, 0, 0, 160) ? 3.0f : 1.5f;
                draw->AddLine(ImVec2(c.x - 8, c.y), ImVec2(c.x + 8, c.y), color, w);
                draw->AddLine(ImVec2(c.x, c.y - 8), ImVec2(c.x, c.y + 8), color, w);
            }
        }
        // A line of text at the top of the screen (row: the second under the first).
        auto banner = [](const char* text, float row) {
            ImDrawList* draw = ImGui::GetForegroundDrawList();
            const ImVec2 size = ImGui::CalcTextSize(text);
            const ImVec2 at(0.5f * (ImGui::GetIO().DisplaySize.x - size.x), 40.0f + row * (size.y + 18.0f));
            draw->AddRectFilled(ImVec2(at.x - 10.0f, at.y - 6.0f), ImVec2(at.x + size.x + 10.0f, at.y + size.y + 6.0f),
                                IM_COL32(0, 0, 0, 170), 6.0f);
            draw->AddText(at, IM_COL32(255, 255, 255, 255), text);
        };
        // As each race starts (its countdown): the headlights are on, and how to toggle them.
        static bool lampTextDue = false;
        if (raceStarted) lampTextDue = true;
        const bool driving = pictureLink.block() ? pictureLink.block()->padDriving != 0 : followingRace; // (a recording does not say)
        if (lampTextDue && followingRace && driving) {
            lampTextDue = false;
            if (lampHint && lampWanted) {
                const PadLink::Input button = padLink.bind[PadLink::Headlight][0];
                const bool pad = padLink.enabled && padFly.gamepad() && button.kind != PadLink::Input::None;
                bannerText = "Lights on, F" + (pad ? " or " + PadLink::inputName(button) : std::string()) + " to toggle";
                bannerUntil = SDL_GetTicks() + 7000;
            }
        }
        if (!followingRace) lampTextDue = false, bannerUntil = 0;
        if (SDL_GetTicks() < bannerUntil) banner(bannerText.c_str(), 1.0f);
        static bool menuHintDone = false; // (this start's: shown its 15 seconds, or the menu opened)
        if (pictureOut && menuHint && !menuHintDone) {
            // Each start in the game: how to find the menu, at the top for 15 seconds, gone once it is opened.
            static uint64_t hintFrom = 0;
            if (menuOpen) {
                menuHintDone = true;
            } else {
                if (!hintFrom && gameLink.live()) hintFrom = SDL_GetTicks();
                if (hintFrom && SDL_GetTicks() - hintFrom < 15000) {
                    banner("EP1ReTraced: Alt+M opens EP1ReTraced's menu (settings, looks; Alt+P photo mode)", 0.0f);
                }
            }
        }
        if (!textureSelection.empty() && (!gameHosted || menuOpen || photo) && !movie.active()) {
            // Textures selected (what the Textures tab's edits go to): said at the top of the screen,
            // with a way to clear them. (Inside the game, only while the menu is open or in photo mode.)
            const ImGuiViewport* view = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(ImVec2(view->WorkPos.x + view->WorkSize.x * 0.5f, view->WorkPos.y + 8.0f), ImGuiCond_Always,
                                    ImVec2(0.5f, 0.0f));
            ImGui::SetNextWindowBgAlpha(0.75f);
            if (ImGui::Begin("##selecting", nullptr,
                             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                 ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove)) {
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "Selecting textures:");
                ImGui::SameLine();
                ImGui::Text("%zu selected", textureSelection.size());
                ImGui::SameLine();
                ImGui::TextDisabled("(Alt: each shown in its colour, Alt+click: in or out)");
                ImGui::SameLine();
                if (ImGui::SmallButton("Clear")) {
                    textureSelection.clear();
                    selectedTexture = -1;
                    selectedUse.clear();
                }
                ImGui::SetItemTooltip("Nothing selected any more");
            }
            ImGui::End();
        }
        // (Inside the game it draws its own flares.)
        if (gameFlares && !gameHosted && swe1rModel >= 0 && !meshScene.flares.empty()) {
            // The game's light flares (0x42c800): within 1500 units and not hidden, the star
            // (sprite 128) at its own size and the halo (127) scaled by min(100 / depth, 2),
            // both turned by (160 - x) / 3 degrees (x across a 320-wide screen); sprites are
            // sized for a 240-high one.
            if (!flareSprites[0]) {
                const int ids[2] = {128, 127};
                for (int i = 0; i < 2; ++i) {
                    uint32_t w = 0, h = 0;
                    std::vector<uint32_t> px;
                    if (swe1r::loadSprite(swe1rDir, ids[i], w, h, px)) {
                        flareSprites[i] = ui.setPreview(2 + i, w, h, px.data(), true);
                        flareSpriteSize[i][0] = float(w);
                        flareSpriteSize[i][1] = float(h);
                    }
                }
            }
            const ImVec2 screen = ImGui::GetIO().DisplaySize;
            const float unit = screen.y / 240.0f;
            const Vec3 fwd = flyCamera.forward(), right = flyCamera.right(), up = flyCamera.up();
            const float t = std::tan(0.5f * flyCamera.fovDeg * DegToRad);
            const float viewAspect = screen.x / std::max(screen.y, 1.0f);
            const float scale = std::max(meshScene.sourceScale, 1e-6f);
            ImDrawList* draw = ImGui::GetBackgroundDrawList();
            for (const auto& f : meshScene.flares) {
                Vec3 v{f[0] - flyCamera.eye.x, f[1] - flyCamera.eye.y, f[2] - flyCamera.eye.z};
                float depth = dot(v, fwd);
                if (depth <= 0.01f || length(v) / scale >= 1500.0f) continue;
                float nx = dot(v, right) / (depth * t * viewAspect), ny = dot(v, up) / (depth * t);
                if (std::fabs(nx) > 1.05f || std::fabs(ny) > 1.05f) continue;
                // Hidden: anything between the eye and the flare's glowing shape.
                float reach = std::max(0.0f, 1.0f - streakLook.radius * 1.2f * scale / std::max(length(v), 1e-6f));
                float eye[3] = {flyCamera.eye.x, flyCamera.eye.y, flyCamera.eye.z};
                float end[3] = {eye[0] + v.x * reach, eye[1] + v.y * reach, eye[2] + v.z * reach};
                if (flareOccluder.blocked(eye, end)) continue;
                ImVec2 c((nx + 1.0f) * 0.5f * screen.x, (1.0f - ny) * 0.5f * screen.y);
                float gameDepth = depth / scale;
                float halo = gameDepth <= 0.1f ? 2.0f : std::min(100.0f / gameDepth, 2.0f);
                float angle = (160.0f - c.x / screen.x * 320.0f) / 3.0f * DegToRad;
                float cs = std::cos(angle), sn = std::sin(angle);
                for (int i = 0; i < 2; ++i) {
                    if (!flareSprites[i]) continue;
                    float s = i == 0 ? 1.0f : halo;
                    float hw = 0.5f * flareSpriteSize[i][0] * s * unit, hh = 0.5f * flareSpriteSize[i][1] * s * unit;
                    auto corner = [&](float x, float y) { return ImVec2(c.x + x * cs - y * sn, c.y + x * sn + y * cs); };
                    draw->AddImageQuad(flareSprites[i], corner(-hw, -hh), corner(hw, -hh), corner(hw, hh), corner(-hw, hh));
                }
            }
        }
        hoveredTexture = -1; // (set again by the menu while the cursor is on one)
        static float statsBottom = 0.0f; // (where the stats end: the recording's dot below them)
        if (pictureOut && pictureLink.block()) showStats = pictureLink.block()->statsShown != 0;
        if (showStats) {
            // The stats, in the top right corner (F): the frame rate shown, the frame and GPU times,
            // the render and display sizes, the upscaler, the bounces.
            const ImGuiIO& io = ImGui::GetIO();
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16.0f, 16.0f), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
            ImGui::SetNextWindowBgAlpha(0.45f);
            ImGui::Begin("##stats", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
            ImGui::Text("EP1ReTraced  CPU %.2f ms  GPU %.2f ms", cpuMs, renderer.gpuTimings()[Renderer::TimerTotal]);
            ImGui::Text("        %.0f frames/s", io.Framerate * float(streamline.presentedFramesPerRender()));
            if (pictureOut && pictureLink.block()) {
                const Swe1rPicture& b = *pictureLink.block();
                ImGui::Text("Game    %.0f fps  %.2f ms (waits %.2f)", b.gameFrameMs > 0.0f ? 1000.0f / b.gameFrameMs : 0.0f, b.gameFrameMs,
                            b.gameWaitMs);
                ImGui::Text("        picture %.1f frames old, %.0f%% repeated", b.pictureAge, 100.0f * b.pictureRepeats);
            }
            const VkExtent2D renderSize = renderer.renderExtent(), outputSize = renderer.outputExtent();
            ImGui::Text("%ux%u -> %ux%u", renderSize.width, renderSize.height, outputSize.width, outputSize.height);
            static const char* modes[] = {"off", "DLAA", "Quality", "Balanced", "Performance", "Ultra Performance"};
            const int mode = std::clamp(int(renderer.upscaleMode()), 0, 5);
            ImGui::Text("DLSS %s%s%s", modes[mode], renderer.rayReconstruction() ? " + RR" : "",
                        streamline.presentedFramesPerRender() > 1 ? " + FG" : "");
            ImGui::Text("%u bounces", maxBounces);
            statsBottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y;
            ImGui::End();
        }
        // A session capture in the game (Alt+L, the DLL's): shown as the recording is, in amber.
        const Swe1rPicture* pictureBlock = pictureOut ? pictureLink.block() : nullptr;
        const bool sessionCapture = pictureBlock && pictureBlock->sessionCapture;
        if ((recorder.recording() || recordPending || sessionCapture || flight.file.is_open()) && !movie.active()) {
            // Recording: a red dot and the time, top right (EP1ReTraced's UI: never in the recording).
            const ImGuiIO& io = ImGui::GetIO();
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16.0f, showStats ? statsBottom + 8.0f : 16.0f), ImGuiCond_Always,
                                    ImVec2(1.0f, 0.0f));
            ImGui::SetNextWindowBgAlpha(0.45f);
            ImGui::Begin("##recording", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
            const float r = ImGui::GetTextLineHeight() * 0.42f;
            const bool blink = (SDL_GetTicks() / 600) % 2 == 0;
            // A dot (blinking while it goes) and its text: bright and dim colours.
            auto line = [&](ImU32 bright, ImU32 dim, bool going, const char* text) {
                const ImVec2 at = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(at.x + r, at.y + ImGui::GetTextLineHeight() * 0.5f), r,
                                                            blink || !going ? bright : dim);
                ImGui::Dummy(ImVec2(r * 2.0f, ImGui::GetTextLineHeight()));
                ImGui::SameLine();
                ImGui::TextUnformatted(text);
            };
            char text[48];
            if (recorder.recording() || recordPending) {
                const int total = int(recorder.seconds());
                if (recorder.recording()) std::snprintf(text, sizeof(text), "REC  %d:%02d", total / 60, total % 60);
                else std::snprintf(text, sizeof(text), "REC  starting");
                line(IM_COL32(230, 30, 30, 255), IM_COL32(120, 20, 20, 255), recorder.recording(), text);
            }
            if (sessionCapture) {
                const uint32_t total = pictureBlock->sessionCaptureSeconds;
                std::snprintf(text, sizeof(text), "CAPTURE  %u:%02u", total / 60, total % 60);
                line(IM_COL32(240, 160, 20, 255), IM_COL32(120, 80, 10, 255), true, text);
            }
            if (flight.file.is_open()) {
                std::snprintf(text, sizeof(text), "FLIGHT  %d:%02d", int(flight.seconds) / 60, int(flight.seconds) % 60);
                line(IM_COL32(230, 30, 30, 255), IM_COL32(120, 20, 20, 255), true, text);
            }
            ImGui::End();
        }
        if (menuOpen) {
            ImGui::SetNextWindowPos(ImVec2(16, 16), ImGuiCond_FirstUseEver);
            // (never larger than the picture: its close button always in reach)
            const ImVec2 room(std::max(ImGui::GetIO().DisplaySize.x - 32.0f, 200.0f), std::max(ImGui::GetIO().DisplaySize.y - 32.0f, 200.0f));
            ImGui::SetNextWindowSizeConstraints(ImVec2(200.0f, 100.0f), room);
            ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 80.0f, ImGui::GetFontSize() * 62.0f), ImGuiCond_FirstUseEver);
            if (menuPlace[2] > 0.0f) {
                const ImVec2 all = ImGui::GetIO().DisplaySize;
                ImGui::SetNextWindowPos(ImVec2(all.x * menuPlace[0], all.y * menuPlace[1]));
                ImGui::SetNextWindowSize(ImVec2(all.x * menuPlace[2], all.y * menuPlace[3]));
            }
            // Opened: on the tab it showed last when opened the same way (held, or as usual).
            const bool rememberedTab = !menuWasOpen && startTab.empty();
            if (rememberedTab) startTab = menuHeld ? heldTab : normalTab;
            shownTab.clear();
            ImGui::Begin(pictureOut ? "Settings  (Alt+M)" : "Settings  (M)", &menuOpen, ImGuiWindowFlags_HorizontalScrollbar);
            if (pictureOut && !menuOpen) pictureLink.requestMenu(false); // its close button
            const float* gpuMs = renderer.gpuTimings();
            ImGui::Text("%.0f fps   GPU %.2f ms", ImGui::GetIO().Framerate * float(streamline.presentedFramesPerRender()),
                        gpuMs[Renderer::TimerTotal]);
            ImGui::SameLine(0.0f, ImGui::GetFontSize() * 2.0f);
            bool notAtStart = !menuAtStart;
            if (ImGui::Checkbox("Do not show at startup", &notAtStart)) menuAtStart = !notAtStart;
            ImGui::SetItemTooltip("%s", pictureOut ? "This menu opens at each start of the game. Checked: only with Alt+M"
                                                   : "This menu opens at each start. Checked: only with M");
            ImGui::SameLine(0.0f, ImGui::GetFontSize() * 2.0f);
            // (a fixed address, opened in the browser only by this click: a new issue with what a report needs already in
            // its text, to read, change and post there, or not)
            auto issueSystem = [&] {
                const VkExtent2D render = renderer.renderExtent(), shown = renderer.displayExtent();
                return std::string("EP1ReTraced: ") + tracerVersion() + (pictureOut ? " (in the game)" : " (on its own)") + "\n" + systemInfo(gpu.physicalDevice) +
                       "\nPicture: " + std::to_string(shown.width) + " x " + std::to_string(shown.height) + ", rendered at " +
                       std::to_string(render.width) + " x " + std::to_string(render.height) + "\nDLSS: " +
                       (renderer.upscaleMode() == Streamline::UpscaleMode::Off ? "off" : Streamline::upscaleModeName(renderer.upscaleMode())) +
                       (renderer.rayReconstruction() ? ", Ray Reconstruction" : "") + (streamline.frameGenEnabled() ? ", Frame Generation" : "") +
                       "\nWindows HDR: " + (displayHdr.enabled ? "on" : "off");
            };
            static uint64_t issuesOpened = 0;
            if (ImGui::Button("Report an issue")) {
                openOutside("https://github.com/HugoLamarche/Episode-I-Racer-ReTraced/issues/new?body=" +
                            urlEncoded("**What happened?**\n\n\n**How to make it happen again** (track, racer, what you did)\n\n\n"
                                       "**This computer**\n```\n" + issueSystem() + "\n```\n"));
                issuesOpened = SDL_GetTicks();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
                ImGui::SetTooltip("Opens a new issue on the project's GitHub page in your browser, with this already written in it.\n"
                                  "Nothing is posted until you do it there; change or remove anything first.\n\n%s", issueSystem().c_str());
            if (issuesOpened && SDL_GetTicks() - issuesOpened < 10000) {
                ImGui::SameLine();
                ImGui::TextUnformatted("Opened in your browser");
            }

            // The tab asked for (--menu-tab, --swe1r-texture) selected once.
            auto openTab = [&](const char* name) {
                if (startTab != name) return ImGuiTabItemFlags(0);
                startTab.clear();
                return ImGuiTabItemFlags(ImGuiTabItemFlags_SetSelected);
            };
            if (ImGui::BeginTabBar("settings")) {
                if (ImGui::BeginTabItem("Settings", nullptr, openTab("Settings") | openTab("Rendering"))) {
                    shownTab = "Settings";
                    // This computer's settings: kept when changed (ClientSettings).
                    ImGui::TextDisabled("For this computer, kept when changed (%s, %s)", clientSettings.path().c_str(),
                                        gameHosted ? "inside the game" : "EP1ReTraced on its own");
                    ImGui::SeparatorText("Quality");
                    {
                        // A preset sets the resolution (DLSS), the bounces and the relief together; any of
                        // them changed on its own: Custom.
                        struct Preset {
                            const char* name;
                            Streamline::UpscaleMode dlss;
                            uint32_t bounces;
                            int relief, steps;
                        };
                        static const Preset presets[] = {
                            {"Low", Streamline::UpscaleMode::UltraPerformance, 2, 1, 8},
                            {"Medium", Streamline::UpscaleMode::Performance, 3, 2, 12},
                            {"High", Streamline::UpscaleMode::Balanced, 4, 3, 16},
                            {"Ultra", Streamline::UpscaleMode::Quality, 6, 3, 24},
                        };
                        const int count = int(IM_ARRAYSIZE(presets));
                        int current = count; // (Custom)
                        for (int p = 0; p < count; ++p)
                            if ((!streamline.dlssSupported() || renderer.upscaleMode() == presets[p].dlss) &&
                                maxBounces == presets[p].bounces && reliefQuality == presets[p].relief && parallaxSteps == presets[p].steps)
                                current = p;
                        if (ImGui::BeginCombo("Preset", current < count ? presets[current].name : "Custom")) {
                            for (int p = 0; p < count; ++p) {
                                if (!ImGui::Selectable(presets[p].name, p == current)) continue;
                                setDlssMode(presets[p].dlss);
                                maxBounces = presets[p].bounces;
                                reliefQuality = presets[p].relief;
                                parallaxSteps = presets[p].steps;
                                settingsChanged = true;
                            }
                            ImGui::EndCombo();
                        }
                        ImGui::SetItemTooltip("Low: DLSS Ultra Performance, 2 bounces, normal maps only\n"
                                              "Medium: Performance, 3 bounces, parallax on what the camera sees\n"
                                              "High: Balanced, 4 bounces, parallax everywhere\n"
                                              "Ultra: Quality, 6 bounces, parallax everywhere, finer");
                    }
                    ImGui::SeparatorText("Rendering");
                    ImGui::BeginDisabled(!streamline.dlssSupported());
                    int mode = int(renderer.upscaleMode());
                    const char* modes[] = {"Off", "DLAA", "Quality", "Balanced", "Performance", "Ultra Performance"};
                    if (ImGui::Combo("DLSS", &mode, modes, IM_ARRAYSIZE(modes))) setDlssMode(Streamline::UpscaleMode(mode));
                    ImGui::EndDisabled();
                    VkExtent2D renderSize = renderer.renderExtent();
                    VkExtent2D outputSize = renderer.outputExtent();
                    ImGui::TextDisabled("render %ux%u -> %ux%u", renderSize.width, renderSize.height, outputSize.width,
                                        outputSize.height);
                    ImGui::BeginDisabled(!streamline.rayReconstructionSupported());
                    bool rr = renderer.rayReconstruction();
                    if (ImGui::Checkbox("Ray Reconstruction", &rr)) setRayReconstruction(rr);
                    ImGui::EndDisabled();
                    ImGui::BeginDisabled(renderer.rayReconstruction());
                    if (ImGui::Checkbox("SVGF denoiser", &denoise)) settingsChanged = true;
                    ImGui::EndDisabled();
                    if (!pictureOut) {
                        ImGui::BeginDisabled(!streamline.frameGenSupported());
                        bool fg = wantFrameGen;
                        if (ImGui::Checkbox("Frame Generation", &fg)) setFrameGeneration(fg);
                        ImGui::EndDisabled();
                    }
                    if (ImGui::Checkbox("VSync", &vsync) && !pictureOut) needsResize = true; // (a new swapchain)
                    ImGui::SetItemTooltip(gameHosted ? "The game's frames wait for the display's refresh; off, they show at once "
                                                       "(tearing where the display allows it)"
                                                     : "Frames wait for the display's refresh");
                    if (pictureOut) {
                        ImGui::SeparatorText("The game's display (next start)");
                        {
                            // The monitors (SDL's), each known by its centre.
                            int count = 0;
                            SDL_DisplayID* displays = SDL_GetDisplays(&count);
                            struct Monitor {
                                std::string name, at;
                                std::string point; // (its centre, "x,y": how the settings of before named it)
                                int w = 0, h = 0; // its pixels
                            };
                            std::vector<Monitor> monitors;
                            for (int i = 0; displays && i < count; ++i) {
                                SDL_Rect b{};
                                SDL_GetDisplayBounds(displays[i], &b);
                                const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(displays[i]);
                                Monitor m;
                                const char* name = SDL_GetDisplayName(displays[i]);
                                m.w = mode ? int(std::lround(mode->w * mode->pixel_density)) : b.w;
                                m.h = mode ? int(std::lround(mode->h * mode->pixel_density)) : b.h;
                                m.name = std::string(name ? name : "Monitor") + " (" + std::to_string(m.w) + "x" + std::to_string(m.h) + ")";
                                // (known by its Windows device name: whatever the display scaling or the monitors' order)
                                m.at = monitorDeviceName(SDL_GetPointerProperty(SDL_GetDisplayProperties(displays[i]),
                                                                                SDL_PROP_DISPLAY_WINDOWS_HMONITOR_POINTER, nullptr));
                                m.point = std::to_string(b.x + b.w / 2) + "," + std::to_string(b.y + b.h / 2);
                                if (m.at.empty()) m.at = m.point;
                                monitors.push_back(m);
                            }
                            SDL_free(displays);
                            int chosen = -1;
                            for (size_t i = 0; i < monitors.size(); ++i)
                                if (monitors[i].at == gameMonitor || monitors[i].point == gameMonitor) chosen = int(i);
                            const Monitor* on = chosen >= 0 ? &monitors[size_t(chosen)] : (monitors.empty() ? nullptr : &monitors[0]);
                            const char* monitorLabel = chosen >= 0 ? monitors[size_t(chosen)].name.c_str()
                                                       : gameMonitor.empty() ? "The primary"
                                                                             : "Not there now (the primary meanwhile)";
                            if (ImGui::BeginCombo("Monitor", monitorLabel)) {
                                if (ImGui::Selectable("The primary", chosen < 0)) gameMonitor.clear(), settingsChanged = true;
                                for (size_t i = 0; i < monitors.size(); ++i) {
                                    ImGui::PushID(int(i));
                                    if (ImGui::Selectable(monitors[i].name.c_str(), int(i) == chosen)) gameMonitor = monitors[i].at, settingsChanged = true;
                                    ImGui::PopID();
                                }
                                ImGui::EndCombo();
                            }
                            // The resolution: automatic (the monitor's, up to 16:9), the monitor's own, sizes, one
                            // given, or the game's own setting.
                            const int mw = on ? on->w : 1920, mh = on ? on->h : 1080;
                            const int aw = (mw * 9 > mh * 16 ? mh * 16 / 9 : mw) & ~1, ah = mh & ~1;
                            const std::string native = std::to_string(mw) + "x" + std::to_string(mh);
                            const char* presets[] = {"1280x720", "1600x900", "1920x1080", "2560x1440", "3840x2160"};
                            std::string label = gameResolution == "auto" ? "Automatic: " + std::to_string(aw) + "x" + std::to_string(ah)
                                              : gameResolution == "game" ? std::string("The game's own setting") : gameResolution;
                            if (gameResolution == native) label += " (the monitor's own)";
                            if (ImGui::BeginCombo("Resolution", label.c_str())) {
                                auto pick = [&](const std::string& text, const std::string& value) {
                                    if (ImGui::Selectable(text.c_str(), gameResolution == value)) gameResolution = value, settingsChanged = true;
                                };
                                pick("Automatic: " + std::to_string(aw) + "x" + std::to_string(ah) + " (the monitor's, up to 16:9)", "auto");
                                pick(native + " (the monitor's own)", native);
                                for (const char* p : presets) pick(p, p);
                                pick("The game's own setting", "game");
                                ImGui::EndCombo();
                            }
                            ImGui::SetItemTooltip("What the game draws at (its HUD and EP1ReTraced's picture with it, then fitted to the "
                                                  "window): its own resolution menu no longer changes it. Its HUD and menus are made "
                                                  "for 4:3 and 16:9: wider may stretch them. From the game's next start.");
                            int custom[2] = {0, 0};
                            if (std::sscanf(gameResolution.c_str(), "%dx%d", &custom[0], &custom[1]) != 2) custom[0] = aw, custom[1] = ah;
                            if (ImGui::InputInt2("Width x height", custom, ImGuiInputTextFlags_EnterReturnsTrue) && custom[0] >= 320 && custom[1] >= 200 &&
                                custom[0] <= 8192 && custom[1] <= 8192) {
                                gameResolution = std::to_string(custom[0] & ~1) + "x" + std::to_string(custom[1] & ~1);
                                settingsChanged = true;
                            }
                            ImGui::SetItemTooltip("Any resolution up to 8192 x 8192 (Enter to set it)");
                            const char* windows[] = {"Borderless, the whole monitor", "A window"};
                            int window = gameWindowed ? 1 : 0;
                            if (ImGui::Combo("Window", &window, windows, 2)) gameWindowed = window == 1, settingsChanged = true;
                            if (gameWindowed) {
                                int size[2] = {0, 0};
                                const bool automatic = std::sscanf(gameWindowSize.c_str(), "%dx%d", &size[0], &size[1]) != 2;
                                bool fitted = automatic;
                                if (ImGui::Checkbox("The resolution's size (fitted to the monitor)", &fitted)) {
                                    gameWindowSize = fitted ? "auto" : "1280x720";
                                    settingsChanged = true;
                                }
                                if (!fitted && ImGui::InputInt2("Window size", size, ImGuiInputTextFlags_EnterReturnsTrue) && size[0] >= 320 && size[1] >= 200 &&
                                    size[0] <= 8192 && size[1] <= 8192) {
                                    gameWindowSize = std::to_string(size[0]) + "x" + std::to_string(size[1]);
                                    settingsChanged = true;
                                }
                            }
                            const VkExtent2D now = pictureLink.captureExtent();
                            if (now.width) ImGui::TextDisabled("Now: %ux%u", now.width, now.height);
                        }
                        if (ImGui::Checkbox("EP1ReTraced shows the frames (next start)", &tracerShows)) settingsChanged = true;
                        ImGui::SetItemTooltip("EP1ReTraced shows the game's frames in a window of its own inside the game's (the "
                                              "game still makes them: its HUD over EP1ReTraced's picture). Off: the game shows them "
                                              "itself. From the next start of the game%s",
                                              hostPresents ? " (on now)" : (gameWindow ? " (off now)" : ""));
                        // Frame generation runs where frames are presented: only EP1ReTraced (64-bit, Vulkan) can run it,
                        // the game's DLL being 32-bit Direct3D 11.
                        ImGui::Indent();
                        ImGui::BeginDisabled(!hostPresents || !streamline.frameGenSupported());
                        bool fg = wantFrameGen && hostPresents;
                        if (ImGui::Checkbox("Frame Generation", &fg)) setFrameGeneration(fg);
                        ImGui::EndDisabled();
                        ImGui::SetItemTooltip("Only when EP1ReTraced shows the frames: frame generation runs where the frames are "
                                              "presented, and only EP1ReTraced can run it (the game's DLL is 32-bit Direct3D 11)%s",
                                              hostPresents ? "" : tracerShows ? ". Restart the game to use it" : "");
                        ImGui::Unindent();
                        const char* paces[] = {"As fast as it can", "A frame behind EP1ReTraced", "In step with EP1ReTraced"};
                        ImGui::Combo("The game's pace", &gamePace, paces, 3);
                        ImGui::SetItemTooltip("In step: each frame the game shows is drawn over EP1ReTraced's picture of that very frame "
                                              "(the HUD, the flames and the pods together), the game holding its frame until it comes; "
                                              "at EP1ReTraced's frame rate (G-Sync shows it smoothly).\n"
                                              "A frame behind: the game waits for EP1ReTraced's picture of the frame before (what the game "
                                              "draws itself, the flames, one frame ahead of the pods).\n"
                                              "As fast as it can: the game never waits and shows EP1ReTraced's newest picture, maybe older");
                    }
                    int bounces = int(maxBounces);
                    if (ImGui::SliderInt("Bounces", &bounces, 1, 16)) {
                        maxBounces = uint32_t(bounces);
                        settingsChanged = true;
                    }
                    ImGui::SetItemTooltip("How many times light is followed from surface to surface: fewer is faster, darker in "
                                          "the corners and with fewer reflections of reflections");
                    if (ImGui::Combo("Relief", &reliefQuality,
                                     "Flat\0Normal maps only\0Parallax on what the camera sees\0Parallax everywhere\0"))
                        settingsChanged = true;
                    ImGui::SetItemTooltip("The textures' depth. Parallax (the surface's bumps hiding one another) is the costly "
                                          "part: everywhere, it is also worked out in reflections and bounced light");
                    {
                        // The textures' filtering (the renderer's samplers).
                        const int values[6] = {0, 1, 2, 4, 8, 16};
                        const char* names = "Bilinear\0Trilinear\0Anisotropic 2x\0Anisotropic 4x\0Anisotropic 8x\0Anisotropic 16x\0";
                        int chosen = 0;
                        for (int i = 0; i < 6; ++i)
                            if (values[i] == renderer.textureFilter()) chosen = i;
                        if (ImGui::Combo("Texture filtering", &chosen, names)) {
                            renderer.setTextureFilter(values[chosen]);
                            settingsChanged = true;
                        }
                        ImGui::SetItemTooltip("Bilinear: the textures at full size everywhere, as the game's (sharp, they shimmer far "
                                              "away). Trilinear: smaller copies as they get further (calm, softer far away). "
                                              "Anisotropic: as sharp as bilinear on the ground ahead and calm too (the best; a "
                                              "little slower)");
                    }
                    ImGui::BeginDisabled(reliefQuality < 2);
                    if (ImGui::SliderInt("Parallax steps", &parallaxSteps, 4, 32)) settingsChanged = true;
                    ImGui::SetItemTooltip("At most (at grazing angles; fewer seen straight on): more is finer and slower");
                    ImGui::EndDisabled();
                    if (ImGui::Checkbox("Heat haze", &heatHazeOn)) settingsChanged = true;
                    ImGui::SetItemTooltip("The hot air rippling just behind the engines");
                    ImGui::SameLine();
                    ImGui::BeginDisabled(!heatHazeOn);
                    ImGui::SetNextItemWidth(10.0f * ImGui::GetFontSize());
                    if (ImGui::SliderFloat("##heatAmount", &heatHazeAmount, 0.0f, 4.0f, "%.2fx")) settingsChanged = true;
                    ImGui::SetItemTooltip("How much (times the track's own, in the Looks tab)");
                    ImGui::EndDisabled();
                    ImGui::Checkbox("Motion blur", &motionBlurOn);
                    ImGui::SetItemTooltip("Off: none, and nothing spent on it");
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Defaults##motionBlur")) {
                        motionBlurOn = true;
                        motionBlurTrack = MotionBlurTrackDefault;
                        motionBlurPod = MotionBlurPodDefault;
                    }
                    ImGui::SetItemTooltip("Motion blur back to its defaults: on, track %.0f deg, pods %.0f deg", MotionBlurTrackDefault,
                                          MotionBlurPodDefault);
                    ImGui::BeginDisabled(!motionBlurOn);
                    ImGui::SliderFloat("Motion blur: track", &motionBlurTrack, 0.0f, 360.0f, "%.0f deg shutter");
                    ImGui::SetItemTooltip("Each pixel of the track (and the sky) blurred along its motion during a camera's shutter: "
                                          "degrees of a frame at 60 fps (at the recording's rate while recording at a fixed rate; 180 "
                                          "is a film camera's), the same whatever EP1ReTraced's frame rate. The track's textures already "
                                          "stretch with speed");
                    ImGui::SliderFloat("Motion blur: pods", &motionBlurPod, 0.0f, 360.0f, "%.0f deg shutter");
                    ImGui::SetItemTooltip("The same for the podracers (pods, engines, cables), apart from the track: neither "
                                          "smears over the other");
                    ImGui::EndDisabled();

                    ImGui::SeparatorText("Display");
                    if (!pictureOut) { // (inside the game: the game's window shows it, below)
                        ImGui::BeginDisabled(!gpu.hdrSupported);
                        bool hdr = wantHdr;
                        if (ImGui::Checkbox("HDR10", &hdr)) setHdr(hdr);
                        ImGui::EndDisabled();
                    } else {
                        ImGui::Checkbox("HDR", &gameHdr);
                        ImGui::SetItemTooltip("When the game's display is in HDR (Windows' HDR setting): %s",
                                              pictureLink.hdrAvailable() ? "it is now" : "it is not now, so SDR");
                    }
                    if (gameHosted) {
                        ImGui::Checkbox("Our sun", &ownSun);
                        ImGui::SetItemTooltip("The sun's disk and glare path traced, the game's sun sprites and flares hidden");
                    }
                    if (gpu.hdrActive || pictureLink.hdr()) {
                        // (moved: the user's, kept over what Windows reports, also when the display changes)
                        if (ImGui::SliderFloat("Paper white (nits)", &displayHdr.paperWhiteNits, 80.0f, 600.0f, "%.0f"))
                            paperWhiteOverride = displayHdr.paperWhiteNits;
                        // A fixed range (one starting at paper white would move this handle with it);
                        // the peak is never below paper white.
                        if (ImGui::SliderFloat("Peak (nits)", &displayHdr.peakNits, 80.0f, 4000.0f, "%.0f", ImGuiSliderFlags_Logarithmic))
                            peakOverride = displayHdr.peakNits;
                        displayHdr.peakNits = std::max(displayHdr.peakNits, displayHdr.paperWhiteNits);
                        if ((paperWhiteOverride > 0.0f || peakOverride > 0.0f) && ImGui::SmallButton("As Windows says")) {
                            paperWhiteOverride = peakOverride = 0.0f;
                            displayHdr = queryHdr();
                        }
                    }

                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Looks", nullptr, openTab("Looks"))) {
                    shownTab = "Looks";
                    // Everything saved in a look (data/swe1r_looks.txt): per track, or the default.
                    {
                        // The data set (its materials and looks), from the next start.
                        std::vector<std::string> sets{""};
                        std::error_code ignored;
                        for (const auto& e : std::filesystem::directory_iterator(utf8Path(dataBase), ignored))
                            if (e.is_directory() && (std::filesystem::exists(e.path() / "swe1r_material.json") ||
                                                     std::filesystem::exists(e.path() / "swe1r_looks.txt")))
                                sets.push_back(e.path().filename().string());
                        auto label = [](const std::string& s) { return s.empty() ? std::string("data (the main set)") : "data\\" + s; };
                        ImGui::SetNextItemWidth(220.0f);
                        if (ImGui::BeginCombo("Data set", label(dataSetChosen).c_str())) {
                            for (const std::string& s : sets)
                                if (ImGui::Selectable(label(s).c_str(), s == dataSetChosen)) {
                                    dataSetChosen = s;
                                    settingsChanged = true;
                                }
                            ImGui::EndCombo();
                        }
                        ImGui::SetItemTooltip("Which set of materials and looks EP1ReTraced uses (a folder in data\\ for another set, to compare)");
                        if (dataSetChosen != dataSet) {
                            ImGui::SameLine();
                            ImGui::TextDisabled("from the next start (now: %s)", label(dataSet).c_str());
                        }
                    }
                    {
                        const bool own = swe1rModel >= 0 && looks.hasTrack(swe1rModel);
                        const bool changed = captureLook() != lookApplied;
                        const int planet = planetOf(swe1rModel);
                        const bool planetOwn = planet >= 0 && looks.hasPlanet(planet);
                        ImGui::TextDisabled("%s%s (saved in data/swe1r_looks.txt: the default, then the planet's, then the track's own, "
                                            "each over the one before)",
                                            own ? "This track's own look" : planetOwn ? "Its planet's look" : "The default look",
                                            changed ? ", changed" : "");
                        if (!looksSaveBlocked.empty())
                            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.6f, 0.3f, 1.0f)), ImGui::TextWrapped("Not saving: %s", looksSaveBlocked.c_str()), ImGui::PopStyleColor();
                        ImGui::BeginDisabled(!looksSaveBlocked.empty());
                        ImGui::BeginDisabled(swe1rModel < 0);
                        if (ImGui::Button("Save for this track")) {
                            const char* name = swe1r::trackName(swe1rModel);
                            // (what differs from its planet's and the default; its lights always its own)
                            swe1r::LookFile::Section mine = differing(look.capture(), lookBelowTrack(swe1rModel));
                            levellights::write(levelLights, mine);
                            looks.setTrack(swe1rModel, mine, name ? name : "");
                            if (saveLooks()) lookApplied = captureLook();
                        }
                        ImGui::EndDisabled();
                        ImGui::SetItemTooltip("This track shows like this from now on (the other tracks keep theirs); only what differs "
                                              "from its planet's look and the default is kept");
                        ImGui::SameLine();
                        ImGui::BeginDisabled(planet < 0);
                        if (ImGui::Button(planet >= 0 ? (std::string("Save for ") + planetNames[planet & 7]).c_str() : "Save for the planet")) {
                            // The planet's: what differs from the default; the track keeps only what differs from it then.
                            swe1r::LookFile::Section below = builtInLook;
                            for (const auto& [k, v] : looks.defaults()) below[k] = v;
                            looks.setPlanet(planet, differing(look.capture(), below), planetNames[planet & 7]);
                            if (own) {
                                const char* name = swe1r::trackName(swe1rModel);
                                swe1r::LookFile::Section mine = differing(looks.track(swe1rModel), lookBelowTrack(swe1rModel));
                                levellights::write(levelLights, mine);
                                if (mine.empty()) looks.removeTrack(swe1rModel);
                                else looks.setTrack(swe1rModel, mine, name ? name : "");
                            }
                            if (saveLooks()) lookApplied = captureLook();
                        }
                        ImGui::EndDisabled();
                        ImGui::SetItemTooltip("Every track of this planet shows like this, but for what each track sets itself");
                        ImGui::SameLine();
                        if (ImGui::Button("Save as the default")) {
                            looks.setDefaults(look.capture()); // (its lights stay the track's own)
                            if (saveLooks()) lookApplied = captureLook();
                        }
                        ImGui::SetItemTooltip("For the tracks without a look of their own");
                        ImGui::EndDisabled(); // (not saving)
                        ImGui::SameLine();
                        ImGui::BeginDisabled(!changed);
                        if (ImGui::Button("Revert")) {
                            revertLook();
                            settingsChanged = true;
                        }
                        ImGui::EndDisabled();
                        if (own) {
                            ImGui::SameLine();
                            if (ImGui::Button("Use the default")) {
                                looks.removeTrack(swe1rModel);
                                saveLooks();
                                revertLook();
                                settingsChanged = true;
                            }
                            ImGui::SetItemTooltip("Forget this track's own look");
                        }
                        // Copy and paste between tracks (many look alike): the look as it shows now.
                        if (ImGui::Button("Copy this look")) {
                            copiedLook = captureLook();
                            const char* name = swe1rModel >= 0 ? swe1r::trackName(swe1rModel) : nullptr;
                            copiedLookFrom = name ? name : swe1rModel >= 0 ? "track " + std::to_string(swe1rModel) : "no track";
                        }
                        ImGui::SetItemTooltip("Every setting of the look as it shows now (changes not saved included)");
                        ImGui::SameLine();
                        ImGui::BeginDisabled(!copiedLook || swe1rModel < 0);
                        const std::string paste = copiedLook ? "Paste onto this track (from " + copiedLookFrom + ")" : std::string("Paste onto this track");
                        if (ImGui::Button(paste.c_str())) {
                            const swe1r::LightStreakLook before = streakLook;
                            look.apply(*copiedLook);
                            levelLights = levellights::read(*copiedLook);
                            selectedLight = -1;
                            lightSelection.clear();
                            const char* name = swe1r::trackName(swe1rModel);
                            looks.setTrack(swe1rModel, captureLook(), name ? name : "");
                            if (saveLooks()) lookApplied = captureLook();
                            rebuildIfStreaksChanged(before);
                            settingsChanged = true;
                        }
                        ImGui::EndDisabled();
                        ImGui::SetItemTooltip("The copied look becomes this track's own, saved at once (Use the default undoes it)");
                    }
                    ImGui::SeparatorText("Placed lights (this track)");
                    {
                        ImGui::BeginDisabled(swe1rModel < 0 || menuScene);
                        ImGui::Checkbox("Edit lights", &editLights);
                        ImGui::SetItemTooltip("Click the picture: a new light where you click (just off the surface); click a light's "
                                              "mark (or in the list): select it; Ctrl+click: add or take out; Shift+click: every one from the "
                                              "last clicked to it. Delete removes the selected. Saved with the track's look (Save for this track)");
                        ImGui::SameLine();
                        ImGui::TextDisabled("%zu light%s", levelLights.size(), levelLights.size() == 1 ? "" : "s");
                        if (editLights) {
                            const bool hasSelected = selectedLight >= 0 && selectedLight < int(levelLights.size());
                            LevelLight& l = hasSelected ? levelLights[size_t(selectedLight)] : lightTemplate;
                            const LevelLight before = l;
                            const std::string what = !hasSelected ? std::string("The next light placed (click the picture)")
                                                     : lightSelection.size() > 1 ? std::to_string(lightSelection.size()) + " lights selected (light " +
                                                                                       std::to_string(selectedLight + 1) + " shown; edits go to all)"
                                                                                 : "Light " + std::to_string(selectedLight + 1) + " (selected)";
                            ImGui::TextDisabled("%s", what.c_str());
                            bool edited = false;
                            edited |= ImGui::ColorEdit3("Colour##light", l.colour, ImGuiColorEditFlags_Float);
                            edited |= ImGui::SliderFloat("Power##light", &l.power, 0.01f, 100.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
                            ImGui::SetItemTooltip("1: as bright as daylight 10 game units from it");
                            edited |= ImGui::SliderFloat("Range##light", &l.range, 5.0f, 1000.0f, "%.0f units", ImGuiSliderFlags_Logarithmic);
                            ImGui::SetItemTooltip("Its light fades out smoothly to nothing there (game units)");
                            edited |= ImGui::SliderFloat("Size##light", &l.size, 0.05f, 10.0f, "%.2f units", ImGuiSliderFlags_Logarithmic);
                            ImGui::SetItemTooltip("Its radius: the softer its shadows, the bigger its bulb");
                            edited |= ImGui::Checkbox("Bulb seen##light", &l.bulb);
                            ImGui::SetItemTooltip("The light itself seen as a glowing sphere (a lamp); else only its light");
                            if (hasSelected) {
                                edited |= ImGui::DragFloat3("Position##light", l.position, 0.1f, 0.0f, 0.0f, "%.1f");
                                if (edited) {
                                    lightTemplate = l; // (the next one alike)
                                    // The others selected: what changed, alone (their other differences kept); moved alike.
                                    const bool colour = std::memcmp(before.colour, l.colour, sizeof(l.colour)) != 0;
                                    const float delta[3] = {l.position[0] - before.position[0], l.position[1] - before.position[1],
                                                            l.position[2] - before.position[2]};
                                    for (int k : lightSelection) {
                                        if (k == selectedLight || k < 0 || k >= int(levelLights.size())) continue;
                                        LevelLight& o = levelLights[size_t(k)];
                                        if (colour) std::memcpy(o.colour, l.colour, sizeof(o.colour));
                                        if (before.power != l.power) o.power = l.power;
                                        if (before.range != l.range) o.range = l.range;
                                        if (before.size != l.size) o.size = l.size;
                                        if (before.bulb != l.bulb) o.bulb = l.bulb;
                                        for (int c = 0; c < 3; ++c) o.position[c] += delta[c];
                                    }
                                }
                                const char* removeLabel = lightSelection.size() > 1 ? "Remove them" : "Remove";
                                if (ImGui::Button(removeLabel) || (ImGui::IsKeyPressed(ImGuiKey_Delete, false) && !ImGui::GetIO().WantTextInput)) {
                                    for (auto k = lightSelection.rbegin(); k != lightSelection.rend(); ++k)
                                        if (*k >= 0 && *k < int(levelLights.size())) levelLights.erase(levelLights.begin() + *k);
                                    selectedLight = -1;
                                    lightSelection.clear();
                                    moveLightNext = false;
                                } else {
                                    ImGui::SameLine();
                                    if (ImGui::Button(moveLightNext ? "Click where it goes..." : "Move to the next click")) moveLightNext = !moveLightNext;
                                    ImGui::SameLine();
                                    if (ImGui::Button("New light")) selectedLight = -1, lightSelection.clear(), moveLightNext = false;
                                    ImGui::SetItemTooltip("Deselect: the next click places a new light (with these settings)");
                                }
                            }
                            if (!levelLights.empty() && ImGui::BeginListBox("##lights", ImVec2(-1.0f, std::min(6.0f, float(levelLights.size())) * ImGui::GetTextLineHeightWithSpacing() + 6.0f))) {
                                for (size_t i = 0; i < levelLights.size(); ++i) {
                                    const LevelLight& li = levelLights[i];
                                    ImGui::PushID(int(i));
                                    ImGui::ColorButton("##c", ImVec4(li.colour[0], li.colour[1], li.colour[2], 1.0f), ImGuiColorEditFlags_NoTooltip, ImVec2(12, 12));
                                    ImGui::SameLine();
                                    char row[96];
                                    std::snprintf(row, sizeof(row), "Light %zu  power %.2f  range %.0f%s", i + 1, li.power, li.range, li.bulb ? "  bulb" : "");
                                    if (ImGui::Selectable(row, lightSelection.count(int(i)) != 0)) clickLight(int(i));
                                    ImGui::PopID();
                                }
                                ImGui::EndListBox();
                            }
                        }
                        ImGui::EndDisabled();
                    }
                    ImGui::SeparatorText("Exposure");
                    ImGui::SliderFloat("Exposure", &exposure, 0.05f, 8.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
                    ImGui::Checkbox("Eye adaptation", &eyeAdaptation);
                    ImGui::SetItemTooltip("The exposure follows the scene, as eyes do: dark places brightened (now x%.2f)", adaptation);
                    ImGui::SameLine();
                    ImGui::BeginDisabled(!eyeAdaptation);
                    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.0f);
                    if (ImGui::SliderFloat("up to", &adaptationMax, 1.0f, 1024.0f, "x%.1f", ImGuiSliderFlags_Logarithmic)) settingsChanged = true;
                    ImGui::SetItemTooltip("The most it brightens a dark scene");
                    ImGui::EndDisabled();
                    ImGui::SeparatorText("Headlights");
                    if (ImGui::SliderFloat("Power##headlights", &darkLamp, 0.05f, 4.0f, "%.2f", ImGuiSliderFlags_Logarithmic)) settingsChanged = true;
                    ImGui::SetItemTooltip("The spots on the noses of the pod's engines (F: on / off)");
                    ImGui::SeparatorText("Glare");
                    ImGui::SliderFloat("Glare", &glareStrength, 0.0f, 0.3f, "%.3f");
                    ImGui::SetItemTooltip("The bright light's glow (the sun, fire, glowing lights): its strength");
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6.0f);
                    ImGui::SliderFloat("size", &glareSize, 1.0f, 8.0f, "%.0f");
                    ImGui::SliderFloat("Glare from", &glareThreshold, 0.25f, 8.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
                    ImGui::SetItemTooltip("How bright a light glares (1 = paper white)");
                    ImGui::SliderFloat("Streaks", &streakStrength, 0.0f, 0.2f, "%.3f");
                    ImGui::SetItemTooltip("The star round the brightest lights: its strength");
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6.0f);
                    ImGui::SliderFloat("long", &streakLength, 0.5f, 0.99f, "%.2f");
                    ImGui::SliderFloat("Streak points", &streakPoints, 2.0f, 12.0f, "%.0f");
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6.0f);
                    ImGui::SliderFloat("angle", &streakAngle, 0.0f, 90.0f, "%.0f deg");
                    ImGui::SliderFloat("Sun through fog", &sunThroughFog, 0.0f, 1.0f, "%.2f");
                    ImGui::SetItemTooltip("The least of the sun's disk the haze lets through (a hazy sky still shows the sun)");
                    ImGui::SeparatorText("Fog");
                    if (ImGui::Checkbox("Fog", &fogOn)) settingsChanged = true;
                    ImGui::SetItemTooltip("Height fog in the path tracer: the distance fades into it, the sun shines through it (light shafts)");
                    ImGui::BeginDisabled(!fogOn);
                    ImGui::SameLine();
                    if (ImGui::ColorEdit3("Colour##fog", fogColour, ImGuiColorEditFlags_NoInputs)) settingsChanged = true;
                    if (ImGui::SliderFloat("Visibility", &fogVisibility, 1.0f, 60000.0f, "%.0f game units", ImGuiSliderFlags_Logarithmic))
                        settingsChanged = true;
                    ImGui::SetItemTooltip("How far one sees through it at the track's lowest point (things that far are 95%% hidden)");
                    if (ImGui::SliderFloat("Thickness", &fogThickness, 10.0f, 20000.0f, "%.0f game units", ImGuiSliderFlags_Logarithmic))
                        settingsChanged = true;
                    ImGui::SetItemTooltip("It thins with height: by e every this much up");
                    if (ImGui::SliderFloat("Sun in the fog", &fogSun, 0.0f, 16.0f, "%.2f")) settingsChanged = true;
                    ImGui::SetItemTooltip("How much sunlight it scatters (the light shafts); 0 = lit by the sky alone");
                    if (ImGui::SliderFloat("Shafts towards the sun", &fogForward, 0.0f, 1.0f, "%.2f")) settingsChanged = true;
                    ImGui::SetItemTooltip("How much of the sunlight the fog throws forwards (the glow and shafts looking towards the sun); the rest it scatters evenly, so it stays lit all round");
                    if (ImGui::SliderFloat("Glow of the fog", &fogGlow, 0.0f, 8.0f, "%.3f", ImGuiSliderFlags_Logarithmic)) settingsChanged = true;
                    ImGui::SetItemTooltip("The light it gives off itself, of its colour (hot haze in a lava cave, a lit mine's dust): it lights what is round it too");
                    ImGui::EndDisabled();
                    ImGui::SeparatorText("Heat haze");
                    if (ImGui::SliderFloat("Heat haze", &heatHaze, 0.0f, 4.0f, "%.2f")) settingsChanged = true;
                    ImGui::SetItemTooltip("Behind the pods' engines the hot air bends and blurs what is behind it (0 = none); "
                                          "inside the game it follows the throttle (%zu exhausts)", heatSources.size());
                    if (ImGui::SliderFloat("Ripple speed", &heatSpeed, 0.0f, 6.0f, "%.2f")) settingsChanged = true;
                    ImGui::SeparatorText("Surfaces");
                    if (ImGui::SliderFloat("Vertex colour tint", &meshTint, 0.0f, 1.0f, "%.2f")) settingsChanged = true;
                    ImGui::SetItemTooltip("The game's vertex colours carry its baked lighting; 0 = textures only (the path tracer lights them), 1 = textures times the vertex colours");
                    if (ImGui::SliderFloat("Painted colours", &vertexHue, 0.0f, 1.0f, "%.2f")) settingsChanged = true;
                    ImGui::SetItemTooltip("The hue of the game's vertex colours alone on the textures (Malastare's purple road, Mon Gazza's blue one), without the shading baked in them");
                    if (ImGui::SliderFloat("Albedo", &meshAlbedo, 0.2f, 2.0f, "%.2fx")) settingsChanged = true;
                    if (ImGui::SliderFloat("Roughness scale", &roughnessScale, 0.0f, 2.0f, "%.2f")) settingsChanged = true;
                    if (ImGui::SliderFloat("Metallic scale", &metallicScale, 0.0f, 2.0f, "%.2f")) settingsChanged = true;
                    if (ImGui::SliderFloat("Emission scale", &emissionScale, 0.0f, 4.0f, "%.2f")) settingsChanged = true;
                    ImGui::SetItemTooltip("Every texture's maps scaled as they are shaded; part of the track's look");
                    ImGui::SeparatorText("Sky");
                    if (ImGui::SliderFloat("Time of day", &timeOfDay, 0.0f, 24.0f, "%.2f h")) settingsChanged = true;
                    if (!renderer.meshHasSky()) ImGui::BeginDisabled();
                    if (ImGui::Checkbox("The track's own sky", &gameSky)) settingsChanged = true;
                    ImGui::SetItemTooltip("The sky dome the game draws round the camera, as the background and the light (importance-sampled); off = the physical sky, sun and clouds");
                    if (ImGui::SliderFloat("Sky brightness", &gameSkyBrightness, 0.0f, 12.0f, "%.2fx")) settingsChanged = true;
                    ImGui::SetItemTooltip("0 = a black sky: no light from it, none seen (the sun below still lights unless it is 0 too)");
                    if (ImGui::SliderFloat("Sun", &gameSkySun, 0.0f, 3.0f, "%.2f")) settingsChanged = true;
                    ImGui::SetItemTooltip("The physical sun on top of the track's sky (0 = lit by the sky alone): the sky has no sun of its own, so without it nothing casts sharp shadows");
                    if (ImGui::Checkbox("The game's sun", &sunFromGame)) settingsChanged = true;
                    ImGui::SetItemTooltip("Where the game puts its sun for this planet, and its colour (set in its code per planet; Mon Gazza and Malastare have none)");
                    if (!swe1rSuns.empty() && swe1rSuns.size() > 1) {
                        ImGui::BeginDisabled(!sunFromGame);
                        if (ImGui::Checkbox("Its second sun", &secondSun)) settingsChanged = true;
                        ImGui::SetItemTooltip("Tatooine's second sun (the game draws two): light from both, its shadows doubled");
                        const swe1r::GameSun& a = swe1rSuns[0];
                        const swe1r::GameSun& b = swe1rSuns[1];
                        float fromSprites = (b.size * b.size) / (a.size * a.size);
                        float shown = secondSunStrength >= 0.0f ? secondSunStrength : fromSprites;
                        ImGui::BeginDisabled(!secondSun);
                        if (ImGui::SliderFloat("Second sun strength", &shown, 0.0f, 2.0f, "%.2f")) {
                            secondSunStrength = shown;
                            settingsChanged = true;
                        }
                        ImGui::SetItemTooltip("Relative to the first sun. Default: the ratio of the two sun sprites' areas (%.2f)", fromSprites);
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Reset##sun2")) {
                            secondSunStrength = -1.0f;
                            settingsChanged = true;
                        }
                        ImGui::EndDisabled();
                        ImGui::EndDisabled();
                    }
                    if (ImGui::Checkbox("Else where the sky is brightest", &sunFromSky)) settingsChanged = true;
                    ImGui::SetItemTooltip("Without the game's sun: turn the sun (keeping the time of day's height) towards the brightest part of the track's sky");
                    if (!renderer.meshHasSky()) ImGui::EndDisabled(); // (the sky's settings only)
                    if (swe1rModel >= 0 || menuScene) {
                        ImGui::SeparatorText("Light streaks");
                        // The track's light flare points: glowing shapes in the colour of one of
                        // the game's flare sprites; their brightness is the "light streaks" entry
                        // in the Textures tab (click one).
                        static int sprites = swe1r::spriteCount(swe1rDir);
                        if (streakPreviewSprite != streakLook.sprite) {
                            uint32_t w = 0, h = 0;
                            std::vector<uint32_t> px;
                            streakPreview = swe1r::loadSprite(swe1rDir, streakLook.sprite, w, h, px)
                                                ? ui.setPreview(1, w, h, px.data()) : ImTextureID{};
                            streakPreviewSprite = streakLook.sprite;
                        }
                        if (streakPreview) {
                            float side = 64.0f * ImGui::GetStyle().FontScaleDpi;
                            ImGui::Image(ImTextureRef(streakPreview), ImVec2(side, side));
                            ImGui::SameLine();
                        }
                        ImGui::BeginGroup();
                        bool lookChanged = ImGui::SliderInt("Flare sprite", &streakLook.sprite, 0, std::max(sprites - 1, 0));
                        ImGui::SetItemTooltip("The out_spriteblock.bin sprite whose colour they take; the game draws 127 and 128 together");
                        lookChanged |= ImGui::SliderInt("Second sprite", &streakLook.sprite2, -1, std::max(sprites - 1, 0));
                        ImGui::SetItemTooltip("Mixed with the first (-1 = none)");
                        lookChanged |= ImGui::SliderFloat("Size", &streakLook.radius, 1.0f, 40.0f, "%.1f game units");
                        lookChanged |= ImGui::Checkbox("Own colour", &streakLook.customColor);
                        if (streakLook.customColor) lookChanged |= ImGui::ColorEdit3("Colour", streakLook.color);
                        ImGui::EndGroup();
                        streakEdited |= lookChanged;
                        ImGui::BeginDisabled(!streakEdited);
                        if (ImGui::Button("Apply to the track")) {
                            // Rebuilds the track (the shapes change); the view stays.
                            if (loadSwe1r(swe1rModel)) settingsChanged = true;
                            streakEdited = false;
                        }
                        ImGui::EndDisabled();
                        ImGui::SetItemTooltip("Rebuilds the track with them (saved with the look, above)");
                    }
                    ImGui::EndTabItem();
                }
                if (!(swe1rModel >= 0 && gameSky) && ImGui::BeginTabItem("Sky", nullptr, openTab("Sky"))) { // (the physical sky's)
                    ImGui::SeparatorText("Sky");
                    ImGui::Checkbox("Day cycle", &dayCycle);
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.0f);
                    ImGui::SliderFloat("hours/s", &dayCycleSpeed, 0.01f, 2.0f, "%.2f", ImGuiSliderFlags_Logarithmic);
                    if (ImGui::SliderFloat("Clouds", &cloudCoverage, 0.0f, 1.0f, "%.2f")) settingsChanged = true;
                    if (ImGui::SliderFloat("Cloud size", &cloudSize, 15.0f, 400.0f, "%.0f units", ImGuiSliderFlags_Logarithmic)) {
                    shownTab = "Sky";
                        settingsChanged = true;
                    }
                    if (ImGui::SliderFloat("Cloud shadows", &cloudShadowStrength, 0.0f, 1.0f, "%.2f")) settingsChanged = true;
                    ImGui::Checkbox("Wind", &windEnabled);
                    ImGui::BeginDisabled(!windEnabled);
                    ImGui::SliderFloat("Wind speed", &windSpeed, 0.0f, 60.0f, "%.1f units/s");
                    ImGui::SliderFloat("Wind direction", &windDirectionDeg, 0.0f, 360.0f, "%.0f deg");
                    ImGui::EndDisabled();

                    ImGui::EndTabItem();
                }
                // The rows of key tables (the Camera tab's controller, the Keys tab).
                struct Shortcut {
                    const char* keys;
                    const char* action;
                    bool inGame, standalone;
                };
                auto table = [&](const char* id, const Shortcut* rows, size_t count) {
                    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) return;
                    for (size_t i = 0; i < count; ++i) {
                        if (pictureOut ? !rows[i].inGame : !rows[i].standalone) continue;
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        // (On its own the shortcuts without Alt.)
                        if (std::strncmp(rows[i].keys, "Mod+", 4) == 0) {
                            if (pictureOut) ImGui::Text("Alt+%s", rows[i].keys + 4);
                            else ImGui::TextUnformatted(rows[i].keys + 4);
                        } else
                            ImGui::TextUnformatted(rows[i].keys);
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(rows[i].action);
                    }
                    ImGui::EndTable();
                };
                if (ImGui::BeginTabItem("Camera", nullptr, openTab("Camera"))) {
                    shownTab = "Camera";
                    ImGui::SeparatorText(pictureOut ? "Free fly (photo mode)" : "Free fly");
                    ImGui::SliderFloat("Field of view", &flyCamera.fovDeg, 15.0f, 100.0f, "%.0f deg");
                    ImGui::SliderFloat("Fly speed  [wheel]", &flySpeed, 0.1f, 2000.0f, "%.1f units/s", ImGuiSliderFlags_Logarithmic);

                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Controller", nullptr, openTab("Controller"))) {
                    shownTab = "Controller";
                    {
                        // Which controller: any connected (its GUID kept), or the first one.
                        const auto pads = PadFly::connectedPads();
                        std::string current = "Automatic (the first connected)";
                        if (!padFly.chosen.empty()) {
                            current = "Not connected (the first meanwhile)";
                            for (const auto& [guid, name] : pads)
                                if (guid == padFly.chosen) current = name;
                        }
                        if (ImGui::BeginCombo("Controller", current.c_str())) {
                            if (ImGui::Selectable("Automatic (the first connected)", padFly.chosen.empty())) {
                                padFly.chosen.clear();
                                settingsChanged = true;
                            }
                            for (size_t i = 0; i < pads.size(); ++i) {
                                ImGui::PushID(int(i));
                                if (ImGui::Selectable(pads[i].second.c_str(), pads[i].first == padFly.chosen)) {
                                    padFly.chosen = pads[i].first;
                                    settingsChanged = true;
                                }
                                ImGui::PopID();
                            }
                            ImGui::EndCombo();
                        }
                        ImGui::SetItemTooltip("The controller EP1ReTraced reads (for the game and for free fly); one not connected: the "
                                              "first one meanwhile");
                        if (padFly.connected()) ImGui::TextDisabled("In use: %s", padFly.name());
                        else ImGui::TextDisabled("No controller connected");
                    }
                    if (pictureOut) {
                        ImGui::SeparatorText("The game's controller");
                        if (ImGui::Checkbox("The game reads it through EP1ReTraced (next start)", &padLink.enabled)) settingsChanged = true;
                        ImGui::SetItemTooltip("The game sees it as its \"EP1ReTraced Gamepad\", set here (the game's own controls menu does "
                                              "not change it): the game's joystick mapping is fixed by EP1ReTraced at each start. The real "
                                              "controllers are left out of its list (else it would come twice); off for a wheel of "
                                              "its own. From the game's next start.");
                        ImGui::BeginDisabled(!padLink.enabled);
                        ImGui::SeparatorText("Layout");
                        ImGui::TextDisabled("Click a slot, then press a button or push a stick or trigger (right-click: clear)");
                        ImGui::TextDisabled("This layout is for driving; in the game's menus, its pause menu, results and cutscenes "
                                            "A confirms, B and Start go back, the D-pad moves");
                        if (ImGui::BeginTable("padLayout", 4, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_RowBg)) {
                            // (the names as wide as they need; the three slots sharing the rest: an analog row's axis,
                            // Invert, its sensitivity)
                            ImGui::TableSetupColumn("action", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("Game menu (Escape)").x);
                            for (int s = 0; s < PadLink::Slots; ++s) ImGui::TableSetupColumn(nullptr, ImGuiTableColumnFlags_WidthStretch, 1.0f);
                            for (int act = 0; act < PadLink::Actions; ++act) {
                                ImGui::TableNextRow();
                                ImGui::TableNextColumn();
                                ImGui::TextUnformatted(PadLink::actionName(act));
                                for (int s = 0; s < PadLink::Slots; ++s) {
                                    ImGui::TableNextColumn();
                                    ImGui::PushID(act * 8 + s);
                                    const bool listening = padLink.listeningAction() == act && padLink.listeningSlot() == s;
                                    const std::string name = listening ? std::string("press...") : PadLink::inputName(padLink.bind[act][s]);
                                    if (ImGui::Button(name.empty() ? "-" : name.c_str(), ImVec2(-1.0f, 0.0f))) {
                                        if (listening) padLink.stopListening();
                                        else padLink.listen(act, s);
                                    }
                                    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                                        padLink.bind[act][s] = PadLink::Input();
                                        settingsChanged = true;
                                    }
                                    ImGui::PopID();
                                }
                            }
                            for (int an = 0; an < PadLink::Analogs; ++an) {
                                ImGui::TableNextRow();
                                ImGui::TableNextColumn();
                                ImGui::TextUnformatted(PadLink::analogName(an));
                                ImGui::TableNextColumn();
                                ImGui::PushID(100 + an);
                                const bool listening = padLink.listeningAnalog() == an;
                                const std::string name = listening ? std::string("move it...") : PadLink::axisName(padLink.analog[an].axis);
                                if (ImGui::Button(name.c_str(), ImVec2(-1.0f, 0.0f))) {
                                    if (listening) padLink.stopListening();
                                    else padLink.listenAnalog(an);
                                }
                                if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) padLink.analog[an] = PadLink::Analog(), settingsChanged = true;
                                ImGui::TableNextColumn();
                                if (ImGui::Checkbox("Invert", &padLink.analog[an].invert)) settingsChanged = true;
                                ImGui::TableNextColumn();
                                ImGui::SetNextItemWidth(-1.0f);
                                if (ImGui::SliderFloat("##sensitivity", &padLink.analog[an].sensitivity, 0.25f, 4.0f, "x%.2f",
                                                       ImGuiSliderFlags_Logarithmic))
                                    settingsChanged = true;
                                ImGui::SetItemTooltip("Sensitivity: its travel times this (above 1, full sooner)");
                                ImGui::PopID();
                            }
                            ImGui::EndTable();
                        }
                        if (padLink.analog[PadLink::Brake].axis >= 0 && padLink.analog[PadLink::Brake].axis == padLink.analog[PadLink::Throttle].axis)
                            ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.2f, 1.0f), "The throttle and the brake are on the same axis: both at once");
                        if (ImGui::Button("Default layout")) padLink.setDefaultLayout();
                        ImGui::SetItemTooltip("Left stick: turn and nose; right stick: roll; RT throttle, LT brake; A boost, B / RB "
                                              "slide, X repair, Y camera, LB look back; D-pad camera, look back, roll; View special; "
                                              "Menu the game's menu");
                        ImGui::SeparatorText("Sticks and triggers");
                        if (ImGui::SliderFloat("Deadzone", &padLink.deadzone, 0.0f, 0.4f, "%.2f")) settingsChanged = true;
                        if (ImGui::SliderFloat("Steering curve", &padLink.steerCurve, 0.5f, 3.0f, "%.2f")) settingsChanged = true;
                        ImGui::SetItemTooltip("1: the stick's travel as it is; higher: finer steering near the centre");
                        if (ImGui::Checkbox("Skip the game's deadzone", &padLink.compensateGameDeadzone)) settingsChanged = true;
                        ImGui::SetItemTooltip("The game ignores the first 15% of each axis; skipped, the stick's first move counts");
                        if (ImGui::Checkbox("A kick on the throttle's trigger when the boost is ready", &padLink.boostPulse))
                            settingsChanged = true;
                        ImGui::SetItemTooltip("Two taps on the throttle's trigger as the boost becomes ready (the game's yellow "
                                              "light): the DualSense's trigger vibrates, an Xbox pad's trigger motor runs");
                        ImGui::BeginDisabled(!padLink.boostPulse);
                        if (ImGui::SliderFloat("Kick strength", &padLink.boostPulseStrength, 0.25f, 2.0f, "%.2fx")) settingsChanged = true;
                        ImGui::EndDisabled();
                        ImGui::TextDisabled("Boost: %s", padLink.boostState == 2 ? "ready" : padLink.boostState == 1 ? "charging" : "not ready");
                        ImGui::SeparatorText("Force feedback");
                        if (ImGui::Checkbox("On, whatever the game's menu says (next start)", &padLink.ffbForceOn)) settingsChanged = true;
                        ImGui::SetItemTooltip("The game's force feedback set on, every category at full, at each start: the strengths "
                                              "below are where it is set");
                        for (int c = 0; c < SWE1R_FFB_CATEGORIES; ++c) {
                            ImGui::PushID(200 + c);
                            if (ImGui::SliderFloat(PadLink::ffbName(c), &padLink.ffbGain[c], 0.0f, 2.0f, padLink.ffbGain[c] == 0.0f ? "off" : "%.2fx"))
                                settingsChanged = true;
                            ImGui::PopID();
                        }
                        if (ImGui::SliderFloat("Rumble strength", &padLink.rumbleStrength, 0.0f, 2.0f, "%.2fx")) settingsChanged = true;
                        if (ImGui::Checkbox("Trigger rumble (Xbox)", &padLink.triggerRumble)) settingsChanged = true;
                        ImGui::SetItemTooltip("The game's impacts and pushes on the trigger of their side");
                        if (ImGui::Checkbox("Adaptive triggers (DualSense)", &padLink.adaptiveTriggers)) settingsChanged = true;
                        ImGui::SetItemTooltip("The game's springs and dampers (a stiff stick on a force feedback joystick) as the "
                                              "triggers' resistance: the G-forces on the throttle, mud and ice on both");
                        ImGui::BeginDisabled(!padLink.adaptiveTriggers);
                        if (ImGui::SliderFloat("Brake pedal feel (DualSense)", &padLink.brakeFeel, 0.0f, 1.0f,
                                               padLink.brakeFeel == 0.0f ? "off" : "%.2f"))
                            settingsChanged = true;
                        ImGui::SetItemTooltip("While driving, the brake's trigger stiffens from where the brake bites, as a pedal");
                        ImGui::EndDisabled();
                        if (ImGui::Checkbox("HD haptics (DualSense on USB)", &padLink.hdHaptics)) settingsChanged = true;
                        ImGui::SetItemTooltip("The game's effects played on the DualSense's actuators as sound (the engine at its own "
                                              "frequency, impacts as thumps), instead of its rumble. Only with the USB cable: "
                                              "on Bluetooth its rumble plays them.");
                        ImGui::BeginDisabled(!padLink.hdHaptics);
                        if (ImGui::SliderFloat("Haptics strength", &padLink.hapticStrength, 0.0f, 2.0f, "%.2fx")) settingsChanged = true;
                        ImGui::EndDisabled();
                        ImGui::TextDisabled("Haptics: %s", padLink.hapticsState().c_str());
                        ImGui::EndDisabled();
                        const char* parts[5] = {"Heavy motor", "Light motor", "Left trigger", "Right trigger", "Resistance"};
                        for (int i = 0; i < 5; ++i) {
                            ImGui::ProgressBar(padLink.shown[i], ImVec2(140.0f, 0.0f), "");
                            ImGui::SameLine();
                            ImGui::TextUnformatted(parts[i]);
                        }
                    }
                    ImGui::SeparatorText(pictureOut ? "Free fly (photo mode)" : "Free fly");
                    const Shortcut pad[] = {
                        {"Left stick", "Fly forward / back, sideways", true, true},
                        {"Right stick", "Look", true, true},
                        {"RB / LB", "Up / down", true, true},
                        {"RT / LT", "Faster (up to 4x) / slower (down to 1/4), gradually", true, true},
                        {"D-pad up / down", "Fly speed: faster / slower (held, like the wheel)", true, true},
                        {"D-pad left / right", "Field of view: narrower / wider (held)", true, true},
                    };
                    table("pad", pad, IM_ARRAYSIZE(pad));
                    ImGui::TextDisabled("%s", pictureOut ? "It flies in photo mode (the game sees it at rest meanwhile)"
                                                         : "It flies in free fly while this window has the focus");
                    ImGui::SliderFloat("Look speed", &padFly.lookSpeed, 0.2f, 6.0f, "%.2f rad/s");
                    ImGui::SliderFloat("Smoothing", &padFly.smoothing, 0.0f, 2.0f, "%.2f s");
                    ImGui::SetItemTooltip("How long the camera takes to follow the sticks and triggers (0: at once): eases moves "
                                          "in and out for smooth recordings");
                    ImGui::SliderFloat("Response curve", &padFly.curve, 1.0f, 4.0f, "%.2f");
                    ImGui::SetItemTooltip("1: the stick's travel as it is; higher: finer control near the centre");
                    ImGui::Checkbox("Invert look up / down", &padFly.invertY);
                    ImGui::Separator();
                    if (ImGui::Button("Defaults")) {
                        // (every setting of this tab as it comes; kept in the settings file like the others)
                        const PadFly fresh;
                        padFly.lookSpeed = fresh.lookSpeed;
                        padFly.smoothing = fresh.smoothing;
                        padFly.curve = fresh.curve;
                        padFly.invertY = fresh.invertY;
                        padFly.deadzone = fresh.deadzone;
                        padLink.setDefaults();
                        padFly.chosen.clear();
                        settingsChanged = true;
                    }
                    ImGui::SetItemTooltip("Every setting of this tab back to how it comes");
                    ImGui::EndTabItem();
                }
                texturesTabOpen = false;
                if (ImGui::BeginTabItem("SWE1R", nullptr, openTab("SWE1R"))) {
                    shownTab = "SWE1R";
                    {
                        // The running game, through the EP1ReTraced probe.
                        const Swe1rBridge& game = gameLink.state();
                        if (!gameLink.live()) {
                            ImGui::TextDisabled("The game is not running (or has no EP1ReTraced probe)");
                        } else if (!game.racing) {
                            ImGui::Text("The game is running (frame %u), not racing", game.frame);
                        } else {
                            ImGui::Text("The game races: planet %d, track %d, %u pods (frame %u)", game.planet,
                                        game.planetTrackNumber, game.podCount, game.frame);
                        }
                        if (!pictureOut) { // (inside the game it always follows, and replaces: see the share below)
                            if (ImGui::Checkbox("Follow the game", &followGame)) settingsChanged = true;
                            ImGui::SetItemTooltip("While the game races: its track and its camera");
                            ImGui::SameLine();
                            if (ImGui::Checkbox("Replace its track and pods", &replaceGameWorld)) settingsChanged = true;
                            ImGui::SetItemTooltip("The game leaves out what EP1ReTraced draws and only draws the rest (effects, sprites, HUD)");
                        }
                        {
                            if (ImGui::SliderFloat("Path traced share", &pathTracedShare, 0.0f, 100.0f, "%.0f%%")) wiping = false;
                            ImGui::SetItemTooltip("To compare: part of the picture as EP1ReTraced shows it, the rest as the game draws it "
                                                  "alone (both drawn in every frame). Where the game's own picture is not "
                                                  "to be had (EP1ReTraced on its own, a replay, flying about), EP1ReTraced draws the game's "
                                                  "look itself: its textures and baked colours, no light of its own");
                            // The wipe between the two (O / P): old against new, in the game and in recordings.
                            if (ImGui::Button("Original  [O]")) wipeToward(0.0f);
                            ImGui::SetItemTooltip("Wipe to the game's own picture (animated)");
                            ImGui::SameLine();
                            if (ImGui::Button("Path traced  [P]")) wipeToward(100.0f);
                            ImGui::SetItemTooltip("Wipe to EP1ReTraced's picture (animated)");
                            ImGui::SameLine();
                            if (ImGui::Button("Half  [U]")) wipeToward(50.0f);
                            ImGui::SetItemTooltip("Wipe to half and half (animated)");
                            if (ImGui::TreeNode("Wipe settings")) {
                                ImGui::SliderFloat("Wipe time", &wipe.seconds, 0.1f, 10.0f, "%.2f s", ImGuiSliderFlags_Logarithmic);
                                const char* easings[] = {"Linear", "Smooth", "Smoother"};
                                ImGui::Combo("Easing", &wipe.easing, easings, 3);
                                const char* sides[] = {"From the right", "From the left"};
                                int side = wipe.gameLeft ? 1 : 0;
                                if (ImGui::Combo("The game's side", &side, sides, 2)) wipe.gameLeft = side == 1;
                                ImGui::SetItemTooltip("Where the game's own picture comes in from");
                                ImGui::SliderInt("Line", &wipe.divider, 0, 16, wipe.divider ? "%d px" : "none");
                                ImGui::TreePop();
                            }
                        }
                        bool gameCamera = cameraMode == CameraMode::Game;
                        if (ImGui::Checkbox(pictureOut ? "Game camera" : "Game camera  [P: free fly]", &gameCamera)) {
                            setCamera(gameCamera ? CameraMode::Game : CameraMode::Free);
                            settingsChanged = true;
                        }
                        ImGui::SetItemTooltip("Off: fly about the race freely: WASD, E/Q up/down, Shift x2, Ctrl /2, the wheel sets the speed, right mouse button held to look (the game's pod gets no keys meanwhile)");
                        ImGui::TextDisabled("%zu of the game's mesh groups path traced (pods, debris, objects)", genericGroups.size());
                        if (ImGui::Checkbox("Detailed racers", &detailedRacers)) {
                            if (swe1rModel >= 0 || menuScene) loadSwe1r(menuScene ? swe1r::NoTrack : swe1rModel);
                            settingsChanged = true;
                        }
                        ImGui::SetItemTooltip("The other racers as their detailed pods (as in the hangar, with their binder), instead of "
                                              "the low-detail one-piece bodies the game shows for them");
                        if (ImGui::Checkbox("Path traced beam", &traceBinder)) {
                            if (swe1rModel >= 0 || menuScene) loadSwe1r(menuScene ? swe1r::NoTrack : swe1rModel);
                            settingsChanged = true;
                        }
                        ImGui::SetItemTooltip("The energy binder's beam between the engines path traced (its textures 669 and 1411: their glow "
                                              "in the glow editor); off: the game draws it");
                        if (!pictureOut && gameLink.live() && game.racing) {
                            ImGui::TextDisabled("Its mesh groups: %u drawn, %u left to EP1ReTraced; %u models loaded", game.meshGroupsDrawn,
                                                game.meshGroupsSkipped, game.loadedModelCount);
                            if (game.podCount > 0) {
                                // What the game animates on the first pod, live (to compare with what shows).
                                const Swe1rBridgePod& p = game.pods[0];
                                auto scale = [&](int slot, int row) {
                                    const float* m = p.parts[slot] + row * 4;
                                    return std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
                                };
                                ImGui::TextDisabled("Pod 1 smoke: scroll %d %d / %d %d, colour %u %u %u %u / %u %u %u %u",
                                                    p.smokeUv[0][0], p.smokeUv[0][1], p.smokeUv[1][0], p.smokeUv[1][1],
                                                    p.smokeColor[0][0], p.smokeColor[0][1], p.smokeColor[0][2], p.smokeColor[0][3],
                                                    p.smokeColor[1][0], p.smokeColor[1][1], p.smokeColor[1][2], p.smokeColor[1][3]);
                                ImGui::TextDisabled("Pod 1 sizes: smoke %.2f %.2f %.2f, fire %.2f %.2f / %.2f %.2f", scale(69, 0), scale(69, 1),
                                                    scale(69, 2), scale(42, 1), scale(43, 1), scale(28, 1), scale(29, 1));
                            }
                        }
                    }
                    // Star Wars Episode I Racer tracks, read from the game's files.
                    if (swe1rTracks.empty()) swe1rTracks = swe1r::trackModels(swe1rDir);
                    if (pictureOut) {
                        // (Inside the game: its track and pods.)
                    } else if (swe1rTracks.empty()) {
                        ImGui::TextWrapped("No game files found in %s (--swe1r-dir sets the data/lev01 folder).",
                                           swe1rDir.c_str());
                    } else {
                        auto trackLabel = [](int model) {
                            const char* name = swe1r::trackName(model);
                            return std::string(name ? name : "Track") + " (model " + std::to_string(model) + ")";
                        };
                        std::string current = swe1rModel >= 0 ? trackLabel(swe1rModel) : "none";
                        if (ImGui::BeginCombo("Track", current.c_str())) {
                            for (int model : swe1rTracks) {
                                if (ImGui::Selectable(trackLabel(model).c_str(), model == swe1rModel) && model != swe1rModel) {
                                    if (loadSwe1r(model)) overlookMesh();
                                    settingsChanged = true;
                                }
                            }
                            ImGui::EndCombo();
                        }
                        if (swe1rModel >= 0) {
                            if (meshScene.animated()) {
                                ImGui::Checkbox("Animate", &meshAnimate);
                                ImGui::SameLine();
                                ImGui::TextDisabled("%zu moving parts, %zu scrolling textures, %.0f s",
                                                    meshScene.animatedNodes.size(), meshScene.uvTracks.size(), meshAnimTime);
                            }
                            if (ImGui::Button("Overlook the track")) overlookMesh();
                            ImGui::SameLine();
                            ImGui::BeginDisabled(!meshScene.hasStartView);
                            if (ImGui::Button("The start")) viewStart();
                            ImGui::EndDisabled();
                            ImGui::SameLine();
                            if (ImGui::Button("Remove the track")) {
                                renderer.setMeshScene(MeshScene{});
                                meshScene = {};
                                selectedTexture = -1;
                                swe1rModel = -1;
                                settingsChanged = true;
                            }
                            ImGui::Text("%u triangles", renderer.meshTriangleCount());
                            if (!swe1rRacers.empty()) {
                                const char* podName = swe1rPod >= 0 && swe1rPod < int(swe1rRacers.size()) ? swe1rRacers[size_t(swe1rPod)].name.c_str() : "none";
                                if (ImGui::BeginCombo("Pod at the start", podName)) {
                                    if (ImGui::Selectable("none", swe1rPod < 0) && swe1rPod >= 0) {
                                        swe1rPod = -1;
                                        if (loadSwe1r(swe1rModel)) settingsChanged = true;
                                    }
                                    for (int i = 0; i < int(swe1rRacers.size()); ++i) {
                                        if (ImGui::Selectable(swe1rRacers[size_t(i)].name.c_str(), i == swe1rPod) && i != swe1rPod) {
                                            swe1rPod = i;
                                            if (loadSwe1r(swe1rModel)) settingsChanged = true;
                                        }
                                    }
                                    ImGui::EndCombo();
                                }
                                ImGui::SetItemTooltip("Put together from its parts as the game does, from the racer tables in SWEP1RCR.EXE");
                            }
                        }
                    }
                    if (swe1rModel >= 0 || menuScene) {
                        ImGui::SeparatorText("Light streaks");
                        if (ImGui::Checkbox("The game's flare sprites", &gameFlares)) settingsChanged = true;
                        ImGui::SetItemTooltip("Draws its two flare sprites over the picture at each light streak, as the game does (unless something hides it)");
                        if (ImGui::Checkbox("Whatever the track", &allLightStreaks)) {
                            if (loadSwe1r(swe1rModel)) settingsChanged = true;
                        }
                        ImGui::SetItemTooltip("The game draws its light flares on every track that lists them, except on Ando Prime, where only Ando Prime Centrum gets them");
                    }
                    ImGui::EndTabItem();
                }
                if ((swe1rModel >= 0 || menuScene) &&
                    ImGui::BeginTabItem("Textures", nullptr, openTab("Textures"))) {
                    shownTab = "Textures";
                    texturesTabOpen = true;
                    const int picked = selectedTexture;
                    // The editor's state: the zoom of its previews, the map shown, and what the previews
                    // were made from (made again when that changes), with their values for the readout.
                    static int zoom = 4;
                    static int mapTab = 0;
                    static std::string previewOf;
                    static std::vector<float> previewMask, previewValue;
                    static ImTextureID maskPreview{}, resultPreview{}, normalPreview{};
                    static std::map<int, std::string> stripOf; // per texture: what its strip pictures show
                    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) editHeld = false; // (a drag ended: the next edit is a step of its own)
                    // The textures changed since the file was loaded or saved (marked *).
                    std::set<int> edited;
                    {
                        auto sameUse = [](const MaterialOverride& a, const MaterialOverride& b) {
                            if (a.fields != b.fields) return false;
                            for (const std::string& f : material::changedFields(a.values, b.values))
                                if (a.fields.count(f)) return false;
                            return true;
                        };
                        std::set<int> keys;
                        for (const auto& e : materialTable) keys.insert(e.first);
                        for (const auto& e : savedTable) keys.insert(e.first);
                        for (int t : keys) {
                            const auto a = materialTable.find(t), b = savedTable.find(t);
                            const MaterialParams pa = a != materialTable.end() ? a->second : MaterialParams{};
                            const MaterialParams pb = b != savedTable.end() ? b->second : MaterialParams{};
                            if (!material::changedFields(pa, pb).empty()) edited.insert(t);
                        }
                        // (linked to another preset, or no more, or now)
                        keys.clear();
                        for (const auto& e : materialPresets.links) keys.insert(e.first);
                        for (const auto& e : savedPresets.links) keys.insert(e.first);
                        for (int t : keys) {
                            const auto a = materialPresets.links.find(t), b = savedPresets.links.find(t);
                            const std::string la = a != materialPresets.links.end() ? a->second : std::string();
                            const std::string lb = b != savedPresets.links.end() ? b->second : std::string();
                            const auto oa = materialPresets.own.find(t), ob = savedPresets.own.find(t);
                            const std::set<std::string> none;
                            if (la != lb || (oa != materialPresets.own.end() ? oa->second : none) != (ob != savedPresets.own.end() ? ob->second : none))
                                edited.insert(t);
                        }
                        keys.clear();
                        for (const auto& e : materialUses) keys.insert(e.first);
                        for (const auto& e : savedUses) keys.insert(e.first);
                        for (int t : keys) {
                            const auto a = materialUses.find(t), b = savedUses.find(t);
                            const UseOverrides none;
                            const UseOverrides& ua = a != materialUses.end() ? a->second : none;
                            const UseOverrides& ub = b != savedUses.end() ? b->second : none;
                            bool same = ua.size() == ub.size();
                            for (const auto& [use, o] : ua) {
                                const auto other = ub.find(use);
                                same = same && other != ub.end() && sameUse(o, other->second);
                            }
                            if (!same) edited.insert(t);
                        }
                    }
                    // Undo and redo: the table as it was, the track made again with it (in the background).
                    auto restoreMaterials = [&](std::vector<MaterialState>& from, std::vector<MaterialState>& to) {
                        if (from.empty()) return;
                        to.push_back({materialTable, materialUses, materialPresets});
                        materialTable = std::move(from.back().table);
                        materialUses = std::move(from.back().uses);
                        materialPresets = std::move(from.back().presets);
                        from.pop_back();
                        lastEditFrame = -10;
                        materialUnsaved = true;
                        previewOf.clear();
                        stripOf.clear();
                        reloadInBackground();
                        settingsChanged = true;
                    };
                    const ImGuiIO& keysIo = ImGui::GetIO();
                    const bool typing = keysIo.WantTextInput;
                    ImGui::BeginDisabled(undoSteps.empty());
                    if (ImGui::Button("Undo") || (!typing && !undoSteps.empty() && ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Z)))
                        restoreMaterials(undoSteps, redoSteps);
                    ImGui::EndDisabled();
                    ImGui::SetItemTooltip("Ctrl+Z: the texture settings before the last edit (%zu steps)", undoSteps.size());
                    ImGui::SameLine();
                    ImGui::BeginDisabled(redoSteps.empty());
                    if (ImGui::Button("Redo") || (!typing && !redoSteps.empty() &&
                                                  (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_Y) ||
                                                   ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Z))))
                        restoreMaterials(redoSteps, undoSteps);
                    ImGui::EndDisabled();
                    ImGui::SetItemTooltip("Ctrl+Y (or Ctrl+Shift+Z): the edit undone, again (%zu steps)", redoSteps.size());
                    ImGui::SameLine(0.0f, 2.0f * ImGui::GetFontSize());
                    // Any texture by its number (one not easy to click, or not on this track).
                    static int openNumber = 0;
                    ImGui::SetNextItemWidth(6.0f * ImGui::GetFontSize());
                    const bool entered = ImGui::InputInt("##number", &openNumber, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue);
                    ImGui::SetItemTooltip("A texture's number (the game's texture block)");
                    ImGui::SameLine();
                    if ((ImGui::Button("Open texture #") || entered) && openNumber >= 0) {
                        textureSelection = {openNumber};
                        pickNext = openNumber;
                        previewOf.clear();
                    }
                    ImGui::SetItemTooltip("That texture alone, in the editor (not on this track: no preview, its settings still apply where it is)");

                    // The selection: what an edit goes to (the texture shown is one of them).
                    if (ImGui::Button("Select...")) ImGui::OpenPopup("##selectMany");
                    ImGui::SetItemTooltip("Add a group of textures to the selection: an edit then goes to all of them");
                    if (ImGui::BeginPopup("##selectMany")) {
                        // The pod "this" is: the picked texture's racer, else the start pod (standalone),
                        // else the game's first pod.
                        const swe1r::RacerInfo* racer = nullptr;
                        for (const swe1r::RacerInfo& r : swe1rRacers)
                            if (!racer && picked >= 0 && racerTextures(r).count(picked)) racer = &r;
                        if (!racer && livePodModels.empty() && swe1rPod >= 0 && swe1rPod < int(swe1rRacers.size()))
                            racer = &swe1rRacers[size_t(swe1rPod)];
                        for (const swe1r::RacerInfo& r : swe1rRacers)
                            if (!racer && !livePodModels.empty() && r.podModel == livePodModels[0]) racer = &r;
                        if (ImGui::MenuItem("This track's textures")) {
                            // (the scene's, but the podracers' and the made-up ones: light streaks, untextured)
                            for (int texture : meshScene.materialTextures)
                                if (texture >= 0 && !meshScene.podTextures.count(texture)) textureSelection.insert(texture);
                        }
                        ImGui::SetItemTooltip("Every texture of the track shown now (not the pods')");
                        const std::string podLabel = racer ? racer->name + "'s pod (pod, cockpit, far body)" : std::string("This pod");
                        if (ImGui::MenuItem(podLabel.c_str(), nullptr, false, racer != nullptr)) {
                            const std::set<int> textures = racerTextures(*racer);
                            textureSelection.insert(textures.begin(), textures.end());
                        }
                        ImGui::SetItemTooltip("The racer of the picked texture (else the pod at the start, or the game's first pod)");
                        if (ImGui::MenuItem("Every pod's textures")) {
                            for (const swe1r::RacerInfo& r : swe1rRacers) {
                                const std::set<int> textures = racerTextures(r);
                                textureSelection.insert(textures.begin(), textures.end());
                            }
                        }
                        ImGui::SetItemTooltip("All the racers' pods, cockpits and far bodies");
                        if (ImGui::MenuItem("Every track's textures")) {
                            const auto& sets = texturesOfModels();
                            for (const swe1r::TrackInfo& t : swe1rTrackTable)
                                if (auto it = sets.find(t.model); it != sets.end()) textureSelection.insert(it->second.begin(), it->second.end());
                        }
                        ImGui::SetItemTooltip("All the race tracks' textures (most are not on this track: their settings still change with "
                                              "the selection)");
                        // Never touched: no settings of their own (all the defaults), no preset, no group's
                        // settings: what is left to do.
                        ImGui::Separator();
                        auto untouched = [&](int texture) {
                            const auto it = materialTable.find(texture);
                            return (it == materialTable.end() || material::isDefault(it->second)) && !materialPresets.links.count(texture) &&
                                   !materialUses.count(texture);
                        };
                        auto selectUntouched = [&](const std::set<int>& textures) {
                            for (int texture : textures)
                                if (texture >= 0 && untouched(texture)) textureSelection.insert(texture);
                        };
                        if (ImGui::MenuItem("This track's untouched textures")) {
                            std::set<int> track;
                            for (int texture : meshScene.materialTextures)
                                if (!meshScene.podTextures.count(texture)) track.insert(texture);
                            selectUntouched(track);
                        }
                        ImGui::SetItemTooltip("The track's textures never set yet: all the defaults, no preset, no group's settings");
                        const std::string podUntouchedLabel = racer ? racer->name + "'s untouched textures" : std::string("This pod's untouched textures");
                        if (ImGui::MenuItem(podUntouchedLabel.c_str(), nullptr, false, racer != nullptr)) selectUntouched(racerTextures(*racer));
                        ImGui::SetItemTooltip("That pod's textures (pod, cockpit, far body) never set yet");
                        if (ImGui::MenuItem("Every pod's untouched textures")) {
                            for (const swe1r::RacerInfo& r : swe1rRacers) selectUntouched(racerTextures(r));
                        }
                        ImGui::SetItemTooltip("All the racers' textures never set yet (every pod, not only the ones loaded)");
                        if (!materialPresets.presets.empty()) {
                            ImGui::Separator();
                            for (const auto& entry : materialPresets.presets) {
                                const std::string label = "Linked to " + entry.first;
                                if (ImGui::MenuItem(label.c_str()))
                                    for (const auto& [texture, name] : materialPresets.links)
                                        if (name == entry.first) textureSelection.insert(texture);
                            }
                        }
                        ImGui::EndPopup();
                    }
                    if (!textureSelection.empty()) {
                        ImGui::SameLine();
                        if (ImGui::Button("Clear the selection")) {
                            // (nothing selected: nothing shown in the editor either)
                            textureSelection.clear();
                            selectedTexture = -1;
                            selectedUse.clear();
                        }
                        ImGui::SetItemTooltip("Nothing selected (click a surface to pick a texture again)");
                    }
                    if (textureSelection.size() > 1) {
                        // A summary by where they are (each group can be taken out), the list itself folded.
                        std::set<int> onTrack; // (the textures with maps in this scene)
                        for (const auto& entry : meshScene.mapsAt) onTrack.insert(std::get<0>(entry.first));
                        std::set<int> podSet, trackSet;
                        for (const swe1r::RacerInfo& r : swe1rRacers) {
                            const std::set<int> own = racerTextures(r);
                            podSet.insert(own.begin(), own.end());
                        }
                        for (const swe1r::TrackInfo& t : swe1rTrackTable)
                            if (auto it = texturesOfModels().find(t.model); it != texturesOfModels().end())
                                trackSet.insert(it->second.begin(), it->second.end());
                        // 0 on this track, 1 pods (elsewhere), 2 other tracks, 3 anything else
                        auto groupOf = [&](int t) { return onTrack.count(t) ? 0 : podSet.count(t) ? 1 : trackSet.count(t) ? 2 : 3; };
                        size_t counts[4] = {};
                        for (int t : textureSelection) ++counts[groupOf(t)];
                        ImGui::Text("Selection: %zu", textureSelection.size());
                        static const char* groupNames[4] = {"on this track", "pods elsewhere", "other tracks", "others"};
                        int removeGroup = -1;
                        for (int g = 0; g < 4; ++g) {
                            if (!counts[g]) continue;
                            ImGui::SameLine();
                            ImGui::TextDisabled("%zu %s", counts[g], groupNames[g]);
                            ImGui::SameLine(0.0f, 2.0f);
                            ImGui::PushID(g);
                            if (ImGui::SmallButton("x")) removeGroup = g;
                            ImGui::SetItemTooltip("Take the %s out of the selection", groupNames[g]);
                            ImGui::PopID();
                        }
                        if (removeGroup >= 0)
                            for (auto it = textureSelection.begin(); it != textureSelection.end();)
                                it = groupOf(*it) == removeGroup ? textureSelection.erase(it) : std::next(it);
                        ImGui::TextColored(ImVec4(0.55f, 0.8f, 1.0f, 1.0f), "Edits go to all %zu selected textures (what you change, nothing else)",
                                           textureSelection.size());
                    }
                    ImGui::Separator();
                    if (picked < 0) {
                        ImGui::TextDisabled("Click a surface in the scene to pick its texture");
                    } else {
                        MaterialParams params = shownParams();
                        // The game's files number textures, they do not name them.
                        uint32_t w = 0, h = 0, triangles = 0;
                        const uint32_t* texels = nullptr; // (none: untextured, like the light streaks)
                        bool seeThrough = false; // (its alpha used: cutout or blended)
                        for (size_t m = 0; m < meshScene.materials.size(); ++m) {
                            if (meshScene.materialTextures[m] != picked) continue;
                            const MeshMaterial& material = meshScene.materials[m];
                            if ((material.flags & MeshTextured) && material.width && material.height && !texels) {
                                w = material.width, h = material.height;
                                texels = &meshScene.texels[material.texelOffset];
                            }
                            seeThrough |= (material.flags & (MeshCutout | MeshTranslucent)) != 0;
                        }
                        // (counted again only for another texture or another scene)
                        static std::tuple<int, const void*, size_t> countedFor{INT_MIN, nullptr, 0};
                        static uint32_t counted = 0;
                        const std::tuple<int, const void*, size_t> countNow{picked, meshScene.triangleMaterials.data(), meshScene.triangleCount()};
                        if (countNow != countedFor) {
                            countedFor = countNow;
                            counted = 0;
                            for (uint32_t t = 0; t < meshScene.triangleCount(); ++t)
                                if (meshScene.materialTextures[meshScene.triangleMaterials[t]] == picked) ++counted;
                        }
                        triangles = counted;
                        const char* changedMark = edited.count(picked) ? " *" : "";
                        // (its colour first: the one it shows in the scene, hovered or with Alt held)
                        ImGui::ColorButton("##colour", textureColour(picked),
                                           ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoPicker | ImGuiColorEditFlags_NoDragDrop,
                                           ImVec2(ImGui::GetTextLineHeight(), ImGui::GetTextLineHeight()));
                        if (ImGui::IsItemHovered()) hoveredTexture = picked;
                        ImGui::SetItemTooltip("Its colour in the scene (shown there while hovered, or with Alt held)");
                        ImGui::SameLine();
                        if (picked == swe1r::LightStreakTexture) ImGui::Text("Light streaks (the game's light flares)%s", changedMark);
                        else ImGui::Text("Texture %d%s", picked, changedMark);
                        if (*changedMark) ImGui::SetItemTooltip("Changed since the last save");
                        ImGui::SameLine();
                        if (triangles) ImGui::TextDisabled("%u x %u texels, %u triangles on this track", w, h, triangles);
                        else ImGui::TextDisabled("not on this track: no preview (its settings still apply where it is)");
                        // Where else the game uses it (its tracks, its racers' pods).
                        if (picked >= 0) {
                            std::vector<std::string> tracks, pods;
                            for (const swe1r::TrackInfo& t : swe1rTrackTable)
                                if (auto it = texturesOfModels().find(t.model); it != texturesOfModels().end() && it->second.count(picked))
                                    tracks.push_back(swe1r::trackName(t.model) ? swe1r::trackName(t.model) : "?");
                            for (const swe1r::RacerInfo& r : swe1rRacers)
                                if (racerTextures(r).count(picked)) pods.push_back(r.name);
                            // (every one, or the first few and how many more)
                            auto listed = [](const std::vector<std::string>& names, size_t all, const char* every) {
                                if (names.size() == all && all > 1) return std::string(every) + " (" + std::to_string(all) + ")";
                                std::string text;
                                for (size_t i = 0; i < names.size() && i < 4; ++i) text += (i ? ", " : "") + names[i];
                                if (names.size() > 4) text += " and " + std::to_string(names.size() - 4) + " more";
                                return text;
                            };
                            auto part = [&](const std::vector<std::string>& names, size_t all, const char* one, const char* many, const char* every) {
                                if (names.empty()) return std::string();
                                const bool everyOne = names.size() == all && all > 1;
                                return (everyOne ? std::string() : std::string(names.size() == 1 ? one : many)) + listed(names, all, every);
                            };
                            const std::string onTracks = part(tracks, swe1rTrackTable.size(), "track ", "tracks ", "every track");
                            const std::string onPods = part(pods, swe1rRacers.size(), "pod ", "pods ", "every pod");
                            const std::string where = onTracks + (!onTracks.empty() && !onPods.empty() ? "; " : "") + onPods;
                            if (!where.empty()) {
                                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                                ImGui::TextWrapped("Used on %s", where.c_str());
                                ImGui::PopStyleColor();
                            }
                        }
                        ImGui::TextDisabled("Click a surface: its texture alone; Alt+click: in or out of the selection");
                        bool changed = false, rebuild = false;
                        bool reloadNeeded = false; // the scene rebuilt after the editor (a use's own settings gained or forgotten)
                        // A box ticked or unticked this frame: its fields, now own or not (made after the editor).
                        std::pair<std::vector<std::string>, bool> ownToggle;
                        if (!selectedUse.empty()) {
                            // The mesh group clicked: its own settings over the texture's, when asked.
                            const size_t colon = selectedUse.find(':');
                            const std::string model = selectedUse.substr(0, colon);
                            const uint32_t node = uint32_t(std::strtoul(selectedUse.c_str() + colon + 1, nullptr, 10));
                            uint32_t useTriangles = 0;
                            for (uint32_t t = 0; t < meshScene.triangleCount() && t < meshScene.triangleUses.size(); ++t)
                                if (meshScene.useNames[meshScene.triangleUses[t]] == selectedUse &&
                                    meshScene.materialTextures[meshScene.triangleMaterials[t]] == picked)
                                    ++useTriangles;
                            ImGui::Text("Here: %s %s, mesh group 0x%X (%u of its triangles)", model == "pod" ? "the podracers'" : "model",
                                        model == "pod" ? "" : model.c_str(), node, useTriangles);
                            const auto texUses = materialUses.find(picked);
                            const MaterialOverride* own = nullptr;
                            if (texUses != materialUses.end())
                                if (auto u = texUses->second.find(selectedUse); u != texUses->second.end()) own = &u->second;
                            if (ImGui::Checkbox("This use only", &useOnly)) {
                                params = shownParams();
                                previewOf.clear();
                            }
                            ImGui::SetItemTooltip("This mesh group's own settings over the texture's: the texture's greyed, ticked ones its own");
                            if (useOnly) {
                                ImGui::SameLine();
                                ImGui::TextColored(ImVec4(0.55f, 0.8f, 1.0f, 1.0f), "Greyed: the texture's; tick one to make it this group's");
                            }
                            if (own && useOnly) {
                                ImGui::SameLine();
                                if (ImGui::SmallButton("Back to the texture's"))
                                    ownToggle = {std::vector<std::string>(own->fields.begin(), own->fields.end()), false};
                                ImGui::SetItemTooltip("Forget this mesh group's %zu own settings: it follows the texture's again", own->fields.size());
                            }
                        }
                        const MaterialParams shownBefore = params; // (after the use's line: what an edit changes from)
                        // Copy and paste (through the clipboard, as JSON), the defaults: the texture's
                        // finish only, its Surface settings stay its own.
                        if (ImGui::Button("Copy")) ImGui::SetClipboardText(material::toJson(params).c_str());
                        ImGui::SetItemTooltip("This texture's settings to the clipboard (JSON)");
                        ImGui::SameLine();
                        if (ImGui::Button("Paste")) {
                            MaterialParams pasted;
                            const char* text = ImGui::GetClipboardText();
                            if (text && material::fromJson(text, pasted)) {
                                params = material::withSurfaceOf(pasted, params);
                                changed = true;
                            }
                        }
                        ImGui::SetItemTooltip("The clipboard's settings onto this texture (its Surface settings stay; in the selection, "
                                              "what differs goes to all of it)");
                        ImGui::SameLine();
                        if (ImGui::Button("Revert to the defaults")) {
                            params = material::withSurfaceOf(MaterialParams{}, params);
                            changed = true;
                        }
                        ImGui::SetItemTooltip("Flat roughness 0.6, not metallic, no glow, flat (its Surface settings stay; in the "
                                              "selection, what differs goes to all of it)");
                        // Its preset: settings shared by the textures linked to it (an edit of one of them
                        // changes the preset, so all of them). Linking goes to the whole selection.
                        {
                            std::set<int> targets = textureSelection;
                            targets.insert(picked);
                            const auto link = materialPresets.links.find(picked);
                            const std::string current = link != materialPresets.links.end() ? link->second : std::string();
                            auto linkedCount = [&](const std::string& name) {
                                return size_t(std::count_if(materialPresets.links.begin(), materialPresets.links.end(),
                                                            [&](const auto& e) { return e.second == name; }));
                            };
                            const std::string which = targets.size() > 1 ? "the " + std::to_string(targets.size()) + " selected textures"
                                                                         : std::string("this texture");
                            ImGui::SetNextItemWidth(14.0f * ImGui::GetFontSize());
                            if (ImGui::BeginCombo("Preset", current.empty() ? "(its own settings)" : current.c_str())) {
                                if (ImGui::Selectable("(its own settings)", current.empty())) {
                                    linkTextures(targets, "");
                                    params = shownParams();
                                }
                                ImGui::SetItemTooltip("Unlinked: %s keep the settings they have, as their own", which.c_str());
                                for (const auto& entry : materialPresets.presets) {
                                    const std::string label = entry.first + "  (" + std::to_string(linkedCount(entry.first)) + ")";
                                    if (ImGui::Selectable(label.c_str(), entry.first == current)) {
                                        linkTextures(targets, entry.first);
                                        params = shownParams();
                                    }
                                }
                                ImGui::EndCombo();
                            }
                            ImGui::SetItemTooltip("Link %s to a preset: they take its settings (their Surface settings stay their own), "
                                                  "and follow it from then on", which.c_str());
                            static char presetName[64] = "";
                            static bool renaming = false;
                            ImGui::SameLine();
                            if (ImGui::Button("New...")) {
                                renaming = false;
                                presetName[0] = 0;
                                ImGui::OpenPopup("##presetName");
                            }
                            ImGui::SetItemTooltip("A preset made from this texture's settings, %s linked to it", which.c_str());
                            if (!current.empty()) {
                                ImGui::SameLine();
                                if (ImGui::Button("Rename...")) {
                                    renaming = true;
                                    std::snprintf(presetName, sizeof(presetName), "%s", current.c_str());
                                    ImGui::OpenPopup("##presetName");
                                }
                                ImGui::SameLine();
                                if (ImGui::Button("Delete")) {
                                    // (its textures keep its settings, as their own)
                                    rememberUndo();
                                    for (auto it = materialPresets.links.begin(); it != materialPresets.links.end();) {
                                        if (it->second != current) {
                                            ++it;
                                            continue;
                                        }
                                        materialPresets.own.erase(it->first);
                                        it = materialPresets.links.erase(it);
                                    }
                                    presetGone(current);
                                    materialPresets.presets.erase(current);
                                    materialUnsaved = true;
                                }
                                ImGui::SetItemTooltip("Delete the preset %s: its textures keep its settings, as their own", current.c_str());
                            }
                            if (ImGui::BeginPopup("##presetName")) {
                                if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
                                ImGui::SetNextItemWidth(14.0f * ImGui::GetFontSize());
                                const bool entered = ImGui::InputText("Name", presetName, sizeof(presetName), ImGuiInputTextFlags_EnterReturnsTrue);
                                const std::string name = presetName;
                                const bool taken = materialPresets.presets.count(name) && !(renaming && name == current);
                                if (taken) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "A preset has that name");
                                ImGui::BeginDisabled(name.empty() || taken);
                                if (ImGui::Button(renaming ? "Rename" : "Create") || (entered && !name.empty() && !taken)) {
                                    rememberUndo();
                                    if (!renaming) {
                                        materialPresets.presets[name] = material::withSurfaceOf(textureParams(picked), MaterialParams{});
                                        linkTextures(targets, name);
                                    } else if (name != current) {
                                        auto node = materialPresets.presets.extract(current);
                                        node.key() = name;
                                        materialPresets.presets.insert(std::move(node));
                                        for (auto& entry : materialPresets.links)
                                            if (entry.second == current) entry.second = name;
                                        for (auto& entry : materialPresets.bases)
                                            if (entry.second == current) entry.second = name;
                                        if (auto b = materialPresets.bases.extract(current)) b.key() = name, materialPresets.bases.insert(std::move(b));
                                        if (auto o = materialPresets.baseOwn.extract(current)) o.key() = name, materialPresets.baseOwn.insert(std::move(o));
                                    }
                                    materialUnsaved = true;
                                    params = shownParams();
                                    ImGui::CloseCurrentPopup();
                                }
                                ImGui::EndDisabled();
                                ImGui::SameLine();
                                if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
                                ImGui::EndPopup();
                            }
                            if (materialPresets.presets.count(current) && !editingUse()) {
                                // Its own settings over the preset's (the rest greyed), or the preset itself.
                                if (ImGui::Checkbox("Edit the preset", &presetEdit)) {
                                    params = shownParams();
                                    previewOf.clear();
                                }
                                ImGui::SetItemTooltip("On: the settings shown are the preset's, an edit changes all its %zu textures (their own "
                                                      "settings stay). Off: this texture's, the preset's greyed, ticked ones its own",
                                                      linkedCount(current));
                                // The preset built on another (its settings that one's, but what is edited here).
                                const auto base = materialPresets.bases.find(current);
                                const std::string baseName = base != materialPresets.bases.end() ? base->second : std::string();
                                ImGui::SetNextItemWidth(14.0f * ImGui::GetFontSize());
                                if (ImGui::BeginCombo("Built on", baseName.empty() ? "(nothing: all its own)" : baseName.c_str())) {
                                    const std::vector<std::string> above = material::presetsBuiltOn(materialPresets, current);
                                    if (ImGui::Selectable("(nothing: all its own)", baseName.empty())) {
                                        rememberUndo();
                                        material::setPresetBase(materialPresets, current, "");
                                        materialUnsaved = true;
                                    }
                                    for (const auto& entry : materialPresets.presets) {
                                        if (entry.first == current || std::find(above.begin(), above.end(), entry.first) != above.end()) continue;
                                        if (ImGui::Selectable(entry.first.c_str(), entry.first == baseName)) {
                                            rememberUndo();
                                            material::setPresetBase(materialPresets, current, entry.first);
                                            presetChanged(current);
                                            materialUnsaved = true;
                                            params = shownParams();
                                        }
                                    }
                                    ImGui::EndCombo();
                                }
                                ImGui::SetItemTooltip("Build %s on another preset: it takes that one's settings and follows them, but the "
                                                      "ones ticked as its own (Edit the preset), as a linked texture does with its preset",
                                                      current.c_str());
                                const size_t owned = ownOf(picked).size();
                                if (presetEdit) {
                                    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "Editing %s: its %zu textures follow", current.c_str(),
                                                       linkedCount(current));
                                    if (!baseName.empty()) {
                                        const std::set<std::string>& own = presetOwnOf(current);
                                        ImGui::TextColored(ImVec4(0.55f, 0.8f, 1.0f, 1.0f), "Greyed: %s's; tick one to make it %s's",
                                                           baseName.c_str(), current.c_str());
                                        if (!own.empty()) {
                                            ImGui::SameLine();
                                            if (ImGui::SmallButton("Back to the base")) ownToggle = {std::vector<std::string>(own.begin(), own.end()), false};
                                            ImGui::SetItemTooltip("Forget %s's %zu own settings: all of it follows %s again", current.c_str(),
                                                                  own.size(), baseName.c_str());
                                        }
                                    }
                                } else {
                                    ImGui::TextColored(ImVec4(0.55f, 0.8f, 1.0f, 1.0f), "Greyed: %s's; tick one to make it this texture's",
                                                       current.c_str());
                                    if (owned) {
                                        ImGui::SameLine();
                                        if (ImGui::SmallButton("Back to the preset")) ownToggle = {std::vector<std::string>(ownOf(picked).begin(), ownOf(picked).end()), false};
                                        ImGui::SetItemTooltip("Forget this texture's %zu own settings: all of it follows %s again", owned, current.c_str());
                                    }
                                }
                            }
                        }
                        ImGui::SetNextItemWidth(10.0f * ImGui::GetFontSize());
                        ImGui::SliderInt("Zoom", &zoom, 1, 16, "%dx");

                        // A control's box (This use only; a linked texture): ticked, its fields are this
                        // group's (this texture's) own and the control takes edits; unticked, it is greyed
                        // and shows the texture's (the preset's) value. Otherwise no box. The control is
                        // drawn while the guard returned lives.
                        struct Greyed {
                            bool on;
                            explicit Greyed(bool greyed) : on(greyed) {
                                if (on) ImGui::BeginDisabled();
                            }
                            Greyed(const Greyed&) = delete;
                            ~Greyed() {
                                if (on) ImGui::EndDisabled();
                            }
                        };
                        // The fields that can be own now, of those named (a linked texture's Surface
                        // settings are always its own; outside the two modes: none).
                        auto ownable = [&](std::vector<std::string> names) {
                            const EditMode mode = editMode();
                            const bool layered = mode == EditMode::Preset && !layeredPreset().empty();
                            if (mode != EditMode::Use && mode != EditMode::Linked && !layered) return std::vector<std::string>();
                            if (mode != EditMode::Use)
                                names.erase(std::remove_if(names.begin(), names.end(), material::isSurfaceField), names.end());
                            return names;
                        };
                        // The own boxes' look: the presets' blue (not one of the settings).
                        auto pushOwnStyle = [] {
                            ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.15f, 0.36f, 0.62f, 1.0f));
                            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.22f, 0.46f, 0.75f, 1.0f));
                            ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.28f, 0.54f, 0.85f, 1.0f));
                            ImGui::PushStyleColor(ImGuiCol_CheckMark, ImVec4(0.85f, 0.95f, 1.0f, 1.0f));
                        };
                        // Whose the ticked settings are, and what the unticked follow (for the boxes' words).
                        auto ownWords = [&]() -> std::pair<std::string, std::string> {
                            switch (editMode()) {
                            case EditMode::Use: return {"this mesh group's", "the texture's"};
                            case EditMode::Preset: {
                                const std::string preset = layeredPreset();
                                return {preset + "'s", materialPresets.bases[preset] + "'s"};
                            }
                            default: return {"this texture's", "its preset's"};
                            }
                        };
                        auto ownBox = [&](std::vector<std::string> names) {
                            names = ownable(names);
                            if (names.empty()) return Greyed(false);
                            const EditMode mode = editMode();
                            bool own = std::all_of(names.begin(), names.end(), fieldLive);
                            ImGui::PushID(names[0].c_str());
                            pushOwnStyle();
                            if (ImGui::Checkbox("##own", &own)) ownToggle = {names, own};
                            ImGui::PopStyleColor(4);
                            (void)mode;
                            const auto [whose, follows] = ownWords();
                            ImGui::SetItemTooltip("Ticked: %s own. Unticked: %s (greyed)", whose.c_str(), follows.c_str());
                            ImGui::PopID();
                            ImGui::SameLine();
                            return Greyed(!own);
                        };

                        // Every field of a map's tab (0 roughness .. 3 height: its mask's and the rest of the
                        // tab's; 4 the Surface settings).
                        auto tabFields = [](int tab) {
                            static const char* maskNames[4] = {"roughness", "metallic", "emissive", "height"};
                            static const char* maskFields[] = {"source",      "lo",    "hi",    "invert", "useKey",  "invertKey",
                                                               "key",         "keyTol", "keySoft", "keyLightWeight", "useOutCurve",
                                                               "outLo",       "outHi", "outMin", "outMax"};
                            std::vector<std::string> fields;
                            if (tab < 4)
                                for (const char* f : maskFields) fields.push_back(std::string(maskNames[tab]) + "." + f);
                            static const std::vector<std::vector<std::string>> rest = {
                                {"roughDetail"},
                                {},
                                {"emissiveMultiplier", "emissiveSaturation", "emissiveUseTint", "emissiveTint", "emissivePainted", "halo"},
                                {"heightScale", "normalBlur", "normalStrength"},
                                {"opaque", "game", "traced"}};
                            fields.insert(fields.end(), rest[size_t(tab)].begin(), rest[size_t(tab)].end());
                            return fields;
                        };
                        // How many of a tab's settings are own now (and how many could be).
                        auto ownedOf = [&](int tab) {
                            const std::vector<std::string> names = ownable(tabFields(tab));
                            return std::pair<size_t, size_t>(size_t(std::count_if(names.begin(), names.end(), fieldLive)), names.size());
                        };
                        // The whole tab's box, above its settings: all of them own at once, or none (partly:
                        // some of them).
                        auto ownTabBox = [&](int tab) {
                            const auto [owned, all] = ownedOf(tab);
                            if (!all) return;
                            static const char* what[5] = {"roughness", "metallic", "emission", "relief", "Surface settings"};
                            bool every = owned == all;
                            pushOwnStyle();
                            ImGui::PushItemFlag(ImGuiItemFlags_MixedValue, owned > 0 && !every);
                            const auto [whose, follows] = ownWords();
                            const std::string label = std::string("All its ") + what[tab] + ": " + whose + " own";
                            if (ImGui::Checkbox(label.c_str(), &every)) ownToggle = {ownable(tabFields(tab)), owned < all};
                            ImGui::PopItemFlag();
                            ImGui::PopStyleColor(4);
                            ImGui::SetItemTooltip("Every setting of this tab at once: ticked, %s own; unticked, %s again (%zu of %zu own)",
                                                  whose.c_str(), follows.c_str(), owned, all);
                        };

                        // One mask's controls (see MaskParams); which: 0 roughness .. 3 height.
                        auto maskEditor = [&](MaskParams& m, int which) {
                            bool c = false;
                            static const char* maskNames[4] = {"roughness", "metallic", "emissive", "height"};
                            auto field = [&](const char* name) { return std::string(maskNames[which]) + "." + name; };
                            ImGui::PushID(which);
                            // (the same value inside and outside: one value everywhere, the mask has no effect)
                            if (m.outMin == m.outMax) {
                                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                                ImGui::TextWrapped("Flat: %.3f everywhere. Set Value outside and inside apart to use the mask.", m.outMin);
                                ImGui::PopStyleColor();
                            }
                            ImGui::SeparatorText("Input");
                            {
                                const Greyed g = ownBox({field("source")});
                                c |= ImGui::Combo("Source", &m.source, "Luminance\0Saturation\0");
                                ImGui::SetItemTooltip("What of each texel the mask follows");
                            }
                            {
                                const Greyed g = ownBox({field("lo"), field("hi")});
                                c |= ImGui::DragFloatRange2("Range", &m.lo, &m.hi, 0.005f, 0.0f, 1.0f, "from %.3f", "to %.3f",
                                                            ImGuiSliderFlags_AlwaysClamp);
                                ImGui::SetItemTooltip("The mask rises from 0 to 1 over this range (the same twice: a hard edge)");
                            }
                            {
                                const Greyed g = ownBox({field("invert")});
                                c |= ImGui::Checkbox("Invert", &m.invert);
                            }
                            ImGui::SeparatorText("Colour key");
                            {
                                const Greyed g = ownBox({field("useKey"), field("key")});
                                c |= ImGui::Checkbox("Key", &m.useKey);
                                ImGui::SetItemTooltip("Only the texels near the key colour (Oklab distance)");
                                ImGui::SameLine();
                                float shown[3];
                                for (int k = 0; k < 3; ++k) shown[k] = material::linearToSrgb(m.key[k]);
                                if (ImGui::ColorEdit3("##key", shown, ImGuiColorEditFlags_NoInputs)) {
                                    for (int k = 0; k < 3; ++k) m.key[k] = material::srgbToLinear(shown[k]);
                                    m.useKey = c = true;
                                }
                                ImGui::SameLine();
                                if (ImGui::Button(eyedropper == which + 1 ? "Click a texel..." : "Pick"))
                                    eyedropper = eyedropper == which + 1 ? 0 : which + 1;
                                ImGui::SetItemTooltip("Then click the texture in the scene or a texel of the albedo preview");
                            }
                            ImGui::BeginDisabled(!m.useKey);
                            {
                                const Greyed g = ownBox({field("invertKey")});
                                c |= ImGui::Checkbox("Invert key", &m.invertKey);
                                ImGui::SetItemTooltip("The texels away from the key colour instead (the input range still applies; Invert above flips the whole mask)");
                            }
                            {
                                const Greyed g = ownBox({field("keyTol")});
                                c |= ImGui::SliderFloat("Tolerance", &m.keyTol, 0.0f, 0.5f, "%.3f");
                            }
                            {
                                const Greyed g = ownBox({field("keySoft")});
                                c |= ImGui::SliderFloat("Softness", &m.keySoft, 0.0f, 0.5f, "%.3f");
                            }
                            {
                                const Greyed g = ownBox({field("keyLightWeight")});
                                c |= ImGui::SliderFloat("Lightness weight", &m.keyLightWeight, 0.0f, 2.0f, "%.2f");
                                ImGui::SetItemTooltip("How much a lightness difference counts (0: only the hue and chroma)");
                            }
                            ImGui::EndDisabled();
                            ImGui::SeparatorText("Output");
                            {
                                const Greyed g = ownBox({field("useOutCurve")});
                                c |= ImGui::Checkbox("Output curve", &m.useOutCurve);
                                ImGui::SetItemTooltip("Firms up the mask: a smoothstep over it");
                            }
                            ImGui::BeginDisabled(!m.useOutCurve);
                            {
                                const Greyed g = ownBox({field("outLo"), field("outHi")});
                                c |= ImGui::DragFloatRange2("Curve", &m.outLo, &m.outHi, 0.005f, 0.0f, 1.0f, "from %.3f", "to %.3f",
                                                            ImGuiSliderFlags_AlwaysClamp);
                            }
                            ImGui::EndDisabled();
                            {
                                const Greyed g = ownBox({field("outMin")});
                                c |= ImGui::SliderFloat("Value outside", &m.outMin, 0.0f, 1.0f, "%.3f");
                                ImGui::SetItemTooltip("The map's value where the mask is 0");
                            }
                            {
                                const Greyed g = ownBox({field("outMax")});
                                c |= ImGui::SliderFloat("Value inside", &m.outMax, 0.0f, 1.0f, "%.3f");
                                ImGui::SetItemTooltip("The map's value where the mask is 1");
                            }
                            ImGui::PopID();
                            return c;
                        };

                        // A preview at the zoom, with the readout of the texel under the cursor; a click on
                        // the albedo one takes its colour (the eyedropper, else the map's key).
                        auto preview = [&](ImTextureID image, const char* label, bool albedo) {
                            ImGui::BeginGroup();
                            ImGui::TextUnformatted(label);
                            if (image && w && h) {
                                ImGui::Image(ImTextureRef(image), ImVec2(float(w * zoom), float(h * zoom)));
                                const ImVec2 at = ImGui::GetMousePos(), min = ImGui::GetItemRectMin();
                                const uint32_t x = std::min(w - 1, uint32_t(std::max(0.0f, (at.x - min.x) / float(zoom))));
                                const uint32_t y = std::min(h - 1, uint32_t(std::max(0.0f, (at.y - min.y) / float(zoom))));
                                const size_t i = size_t(y) * w + x;
                                if (ImGui::IsItemHovered() && texels && i < previewMask.size()) {
                                    const uint32_t c = texels[i];
                                    ImGui::SetTooltip("(%u, %u)\nalbedo %u %u %u\nmask %.3f\nvalue %.3f", x, y, c & 255u,
                                                      (c >> 8) & 255u, (c >> 16) & 255u, previewMask[i], previewValue[i]);
                                }
                                if (albedo && texels && ImGui::IsItemClicked()) {
                                    if (setPickedColour(eyedropper ? eyedropper : mapTab + 1, texels[i])) reloadNeeded = true;
                                    eyedropper = 0;
                                    params = shownParams();
                                    previewOf.clear();
                                }
                            }
                            ImGui::EndGroup();
                        };

                        // A texture's previews of one map (tab: 0 roughness .. 3 height): its mask and value
                        // per texel, and as pictures (RGBA8 sRGB) its mask, the map (an emission: its colour
                        // times its mask, on black) and its normal map.
                        auto mapPictures = [](const uint32_t* texels, uint32_t w, uint32_t h, const MaterialParams& params, int tab,
                                              std::vector<float>& mask, std::vector<float>& value, std::vector<uint32_t>& maskTexels,
                                              std::vector<uint32_t>& resultTexels, std::vector<uint32_t>& normalTexels) {
                            material::maskOf(texels, w, h, params, tab, mask, value);
                            const material::Maps maps = material::generate(texels, w, h, params);
                            const size_t n = mask.size();
                            maskTexels.assign(n, 0);
                            resultTexels.assign(n, 0);
                            normalTexels = maps.normal;
                            auto grey = [](float v) {
                                const uint32_t b = uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
                                return b | b << 8 | b << 16 | 0xFF000000u;
                            };
                            const int channel = tab == 0 ? 8 : tab == 1 ? 16 : 0; // in the surface map
                            for (size_t i = 0; i < n && i < maps.surface.size(); ++i) {
                                maskTexels[i] = grey(mask[i]);
                                if (tab == 2) {
                                    const uint32_t e = maps.emissive[i];
                                    const float a = float(e >> 24) / 255.0f;
                                    auto scaled = [&](int shift) { return uint32_t(float((e >> shift) & 255u) * a + 0.5f); };
                                    resultTexels[i] = scaled(0) | scaled(8) << 8 | scaled(16) << 16 | 0xFF000000u;
                                    value[i] = a;
                                } else {
                                    value[i] = float((maps.surface[i] >> channel) & 255u) / 255.0f;
                                    resultTexels[i] = grey(value[i]);
                                }
                            }
                        };

                        MaskParams* masks[4] = {&params.roughness, &params.metallic, &params.emissive, &params.height};
                        // The rest of the selection, next to the controls under the texture in the editor (that
                        // one above, at the zoom): a row each, its number in its colour (shows it in the editor;
                        // x takes it out), then this map's pictures as they are now (albedo, mask, result, and
                        // the normal map for the height; the albedo alone on the Surface tab): an edit shows on
                        // all of them at once. Hovered, it shows in its colour in the scene. Only the textures
                        // on this track have pictures; the others are counted.
                        auto selectionRows = [&](int tab) {
                            if (textureSelection.size() < 2) return;
                            const int pictures = tab == 4 ? 1 : tab == 3 ? 4 : 3;
                            const float side = ImGui::GetFontSize() * 6.0f;
                            const ImGuiStyle& style = ImGui::GetStyle();
                            const std::string title = "The other " + std::to_string(textureSelection.size() - 1) + " selected";
                            ImGui::TextUnformatted(title.c_str());
                            // (its own column: as wide as it, down to the window's bottom but the line under
                            // the editor, at least ten lines; scrolling past that)
                            const float rowWidth = ImGui::GetContentRegionAvail().x;
                            const float height = std::max(ImGui::GetContentRegionAvail().y - 4.0f * ImGui::GetFrameHeightWithSpacing(),
                                                          10.0f * ImGui::GetFontSize());
                            if (ImGui::BeginChild("##others", ImVec2(0.0f, height), ImGuiChildFlags_Borders)) {
                                // Each texture's first textured material in the scene (one pass, not one per texture).
                                std::map<int, const MeshMaterial*> shownBy;
                                for (size_t m = 0; m < meshScene.materials.size(); ++m) {
                                    const MeshMaterial& material = meshScene.materials[m];
                                    if ((material.flags & MeshTextured) && material.width && material.height)
                                        shownBy.emplace(meshScene.materialTextures[m], &material);
                                }
                                int remove = INT_MIN;
                                size_t elsewhere = 0;
                                for (int t : textureSelection) {
                                    if (t == picked) continue; // (above)
                                    const auto found = shownBy.find(t);
                                    if (found == shownBy.end()) { // (not on this track)
                                        ++elsewhere;
                                        continue;
                                    }
                                    const uint32_t tw = found->second->width, th = found->second->height;
                                    const uint32_t* tx = &meshScene.texels[found->second->texelOffset];
                                    ImGui::PushID(t);
                                    // On the left, its number (*: changed since the last save) on a button in its
                                    // colour, dark on it, and x under it; its pictures on its right.
                                    ImGui::BeginGroup();
                                    const float cross = ImGui::GetFrameHeight();
                                    const std::string label = std::to_string(t) + (edited.count(t) ? "*" : "");
                                    const ImVec4 colour = textureColour(t);
                                    auto shade = [&](float k) { return ImVec4(colour.x * k, colour.y * k, colour.z * k, 1.0f); };
                                    ImGui::PushStyleColor(ImGuiCol_Button, shade(0.85f));
                                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, colour);
                                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, shade(0.7f));
                                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.05f, 0.05f, 1.0f));
                                    const float labelWidth = 4.0f * ImGui::GetFontSize();
                                    if (ImGui::Button(label.c_str(), ImVec2(labelWidth, 0.0f))) {
                                        pickNext = t;
                                        previewOf.clear();
                                    }
                                    ImGui::PopStyleColor(4);
                                    if (ImGui::IsItemHovered()) hoveredTexture = t;
                                    const auto rowLink = materialPresets.links.find(t);
                                    ImGui::SetItemTooltip("Show texture %d in the editor (shown in its colour in the scene now)%s%s%s", t,
                                                          edited.count(t) ? "\nChanged since the last save" : "",
                                                          rowLink != materialPresets.links.end() ? "\nLinked to the preset " : "",
                                                          rowLink != materialPresets.links.end() ? rowLink->second.c_str() : "");
                                    if (ImGui::Button("x", ImVec2(cross, 0.0f))) remove = t;
                                    if (ImGui::IsItemHovered()) hoveredTexture = t;
                                    ImGui::SetItemTooltip("Take texture %d out of the selection", t);
                                    ImGui::EndGroup();
                                    ImGui::SameLine();
                                    // Its pictures, side high (as wide as that makes them, up to twice that), made again
                                    // when its settings or the map shown change, while in view.
                                    const float fit = std::min(side / float(th), 2.0f * side / float(tw));
                                    const ImVec2 shown(float(tw) * fit, float(th) * fit);
                                    const uint64_t key = uint64_t(uint32_t(t)) << 3;
                                    if (!ui.thumbnail(key)) ui.thumbnail(key, tw, th, tx);
                                    if (tab < 4) {
                                        const MaterialParams own = materialTable.count(t) ? materialTable[t] : MaterialParams{};
                                        const std::string of = std::to_string(tab) + "/" + material::toJson(own);
                                        std::string& made = stripOf[t];
                                        if (made != of && ImGui::IsRectVisible(ImVec2(rowWidth, side))) {
                                            made = of;
                                            std::vector<float> mask, value;
                                            std::vector<uint32_t> maskTexels, resultTexels, normalTexels;
                                            mapPictures(tx, tw, th, own, tab, mask, value, maskTexels, resultTexels, normalTexels);
                                            ui.thumbnail(key | 1, tw, th, maskTexels.data());
                                            ui.thumbnail(key | 2, tw, th, resultTexels.data());
                                            if (tab == 3) ui.thumbnail(key | 3, tw, th, normalTexels.data());
                                        }
                                    }
                                    for (int k = 0; k < pictures; ++k) {
                                        if (k) ImGui::SameLine();
                                        const ImTextureID image = ui.thumbnail(key | uint64_t(k));
                                        if (image) ImGui::Image(ImTextureRef(image), shown);
                                        else ImGui::Dummy(shown);
                                        static const char* names[4] = {"albedo", "mask", "result", "normal"};
                                        ImGui::SetItemTooltip("Texture %d: %s", t, names[k]);
                                        if (ImGui::IsItemHovered()) hoveredTexture = t;
                                    }
                                    ImGui::PopID();
                                }
                                if (elsewhere) ImGui::TextDisabled("+ %zu with no picture here\n(not on this track, or untextured)", elsewhere);
                                if (remove != INT_MIN) textureSelection.erase(remove);
                            }
                            ImGui::EndChild();
                        };
                        if (ImGui::BeginTabBar("##maps")) {
                            const char* names[5] = {"Roughness", "Metallic", "Emissive", "Height / normal", "Surface"};
                            for (int tab = 0; tab < 5; ++tab) {
                                const ImGuiTabItemFlags select = startMapTab == names[tab] ? ImGuiTabItemFlags_SetSelected : 0;
                                if (select) startMapTab.clear();
                                // (in blue: it has settings of the texture's own, or the group's)
                                const bool hasOwn = ownedOf(tab).first > 0;
                                if (hasOwn) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.8f, 1.0f, 1.0f));
                                const bool open = ImGui::BeginTabItem(names[tab], nullptr, select);
                                if (hasOwn) ImGui::PopStyleColor();
                                if (!open) continue;
                                if (tab != mapTab) previewOf.clear();
                                mapTab = tab;
                                if (tab == 4) {
                                    // Rebuilt: which triangles are solid, and which groups EP1ReTraced draws. Next to
                                    // them, the textures they go to (the one in the editor, the rest of the selection).
                                    if (!ImGui::BeginTable("##surface", 3, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerV)) {
                                        ImGui::EndTabItem();
                                        continue;
                                    }
                                    ImGui::TableSetupColumn("controls", ImGuiTableColumnFlags_WidthFixed, 26.0f * ImGui::GetFontSize());
                                    ImGui::TableSetupColumn("previews", ImGuiTableColumnFlags_WidthFixed);
                                    ImGui::TableSetupColumn("selection", ImGuiTableColumnFlags_WidthStretch);
                                    ImGui::TableNextColumn();
                                    ownTabBox(4);
                                    ImGui::BeginDisabled(!seeThrough && !params.opaque);
                                    {
                                        const Greyed g = ownBox({"opaque"});
                                        bool alpha = !params.opaque;
                                        if (ImGui::Checkbox("See-through (its alpha)", &alpha)) {
                                            params.opaque = !alpha;
                                            rebuild = true;
                                        }
                                        ImGui::SetItemTooltip("Off: solid where the game sees through it. A see-through water over the game's mirrored "
                                                              "copy of the scene becomes a surface: with a low roughness, it reflects instead");
                                    }
                                    ImGui::EndDisabled();
                                    {
                                        const Greyed g = ownBox({"game"});
                                        rebuild |= ImGui::Checkbox("Left to the game", &params.gameDraws);
                                        ImGui::SetItemTooltip("Inside the game: the effects with this texture (a beam, a flare) are drawn by the game, "
                                                              "not path traced. The track itself is always path traced.");
                                    }
                                    {
                                        const Greyed g = ownBox({"traced"});
                                        rebuild |= ImGui::Checkbox("Path traced effect", &params.traced);
                                        ImGui::SetItemTooltip("The effects with this texture path traced though they only blend light (a light cone, "
                                                              "a glow card), so they can be picked and tweaked like the rest");
                                    }
                                    ImGui::TableNextColumn();
                                    previewMask.clear(); // (no map here: no mask readout)
                                    if (w && h) preview(selectedPreview, "Albedo", false);
                                    else ImGui::TextDisabled("Untextured");
                                    ImGui::TableNextColumn();
                                    selectionRows(4);
                                    ImGui::EndTable();
                                    ImGui::EndTabItem();
                                    continue;
                                }
                                // The controls, the edited texture's previews, and the rest of the selection (the
                                // window's width left).
                                if (ImGui::BeginTable("##editor", 3, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerV)) {
                                    const float em = ImGui::GetFontSize();
                                    ImGui::TableSetupColumn("controls", ImGuiTableColumnFlags_WidthFixed, 26.0f * em);
                                    ImGui::TableSetupColumn("previews", ImGuiTableColumnFlags_WidthFixed);
                                    ImGui::TableSetupColumn("selection", ImGuiTableColumnFlags_WidthStretch);
                                    ImGui::TableNextColumn();
                                    ImGui::PushItemWidth(14.0f * em);
                                    ownTabBox(tab);
                                    if (tab == 2) {
                                        {
                                            const Greyed g = ownBox({"emissive.outMax", "emissive.outMin"});
                                            bool glows = params.emissive.outMax > 0.0f || params.emissive.outMin > 0.0f;
                                            if (ImGui::Checkbox("Glows", &glows)) {
                                                params.emissive.outMax = glows ? 1.0f : 0.0f;
                                                if (!glows) params.emissive.outMin = 0.0f;
                                                changed = true;
                                            }
                                        }
                                        {
                                            const Greyed g = ownBox({"emissiveMultiplier"});
                                            changed |= ImGui::SliderFloat("Strength", &params.emissiveMultiplier, 0.0f, 2000.0f, "%.2f",
                                                                          ImGuiSliderFlags_Logarithmic);
                                            ImGui::SetItemTooltip("Emitted light where the mask is 1 (a lamp is about 10)");
                                        }
                                    }
                                    changed |= maskEditor(*masks[tab], tab);
                                    if (tab == 0) {
                                        ImGui::SeparatorText("Detail");
                                        const Greyed g = ownBox({"roughDetail"});
                                        changed |= ImGui::SliderFloat("Detail", &params.roughDetail, -2.0f, 2.0f, "%.2f");
                                        ImGui::SetItemTooltip("Adds the texture's fine luminance detail (grime, panel lines) to the roughness");
                                    } else if (tab == 2) {
                                        ImGui::SeparatorText("Colour");
                                        {
                                            const Greyed g = ownBox({"emissiveSaturation"});
                                            changed |= ImGui::SliderFloat("Saturated from", &params.emissiveSaturation, 0.0f, 1.0f, "%.2f");
                                            ImGui::SetItemTooltip("Texels at least this saturated glow in their own colour; greyer ones (a white core) "
                                                                  "take their saturated neighbours'");
                                        }
                                        {
                                            const Greyed g = ownBox({"emissiveUseTint", "emissiveTint"});
                                            changed |= ImGui::Checkbox("Tint", &params.emissiveUseTint);
                                            ImGui::SetItemTooltip("One colour instead of the texture's");
                                            ImGui::SameLine();
                                            float tint[3];
                                            for (int k = 0; k < 3; ++k) tint[k] = material::linearToSrgb(params.emissiveTint[k]);
                                            if (ImGui::ColorEdit3("##tint", tint, ImGuiColorEditFlags_NoInputs)) {
                                                for (int k = 0; k < 3; ++k) params.emissiveTint[k] = material::srgbToLinear(tint[k]);
                                                params.emissiveUseTint = changed = true;
                                            }
                                            ImGui::SameLine();
                                            if (ImGui::Button(eyedropper == 5 ? "Click a texel...##tint" : "Pick##tint")) eyedropper = eyedropper == 5 ? 0 : 5;
                                        }
                                        {
                                            const Greyed g = ownBox({"emissivePainted"});
                                            changed |= ImGui::Checkbox("Painted colours##glow", &params.emissivePainted);
                                            ImGui::SetItemTooltip("The glow in the colour the game paints the surface with (its vertex colours): one texture, "
                                                                  "green over a gas pool, white over water");
                                        }
                                        {
                                            const Greyed g = ownBox({"halo"});
                                            changed |= ImGui::SliderFloat("Halo", &params.halo, 0.0f, 3.0f, "%.2f");
                                            ImGui::SetItemTooltip("How much the glow lights the rest of the texture round it (a sign's board by its letters)");
                                        }
                                    } else if (tab == 3) {
                                        ImGui::SeparatorText("Relief");
                                        {
                                            const Greyed g = ownBox({"heightScale"});
                                            changed |= ImGui::SliderFloat("Depth", &params.heightScale, 0.0f, 0.5f, "%.3f", ImGuiSliderFlags_Logarithmic);
                                            ImGui::SetItemTooltip("The parallax depth of the relief (scene units; 0 = none, normal map only)");
                                        }
                                        {
                                            const Greyed g = ownBox({"normalBlur"});
                                            changed |= ImGui::SliderInt("Blur", &params.normalBlur, 0, 8);
                                            ImGui::SetItemTooltip("Smooths the height before the normal map");
                                        }
                                        {
                                            const Greyed g = ownBox({"normalStrength"});
                                            changed |= ImGui::SliderFloat("Normal strength", &params.normalStrength, 0.0f, 10.0f, "%.2f");
                                        }
                                    }
                                    ImGui::PopItemWidth();
                                    ImGui::TableNextColumn();
                                    // The previews, made again when what they show changed.
                                    const std::string of = std::to_string(picked) + "/" + std::to_string(tab) + "/" + material::toJson(params);
                                    if (of != previewOf) {
                                        previewOf = of;
                                        std::vector<uint32_t> maskTexels, resultTexels, normalTexels;
                                        mapPictures(texels, w, h, params, tab, previewMask, previewValue, maskTexels, resultTexels, normalTexels);
                                        if (w && h) {
                                            maskPreview = ui.setPreview(4, w, h, maskTexels.data());
                                            resultPreview = ui.setPreview(5, w, h, resultTexels.data());
                                            normalPreview = tab == 3 ? ui.setPreview(6, w, h, normalTexels.data()) : ImTextureID{};
                                        }
                                    }
                                    if (!w || !h) {
                                        ImGui::TextDisabled("Untextured: the settings apply to its whole surface");
                                    } else {
                                        preview(selectedPreview, "Albedo", true);
                                        ImGui::SetItemTooltip("Click a texel: its colour becomes the key (or the eyedropper's)");
                                        ImGui::SameLine();
                                        preview(maskPreview, "Mask", false);
                                        ImGui::SameLine();
                                        preview(resultPreview, "Result", false);
                                        if (tab == 3) {
                                            ImGui::SameLine();
                                            preview(normalPreview, "Normal", false);
                                        }
                                    }
                                    ImGui::TableNextColumn();
                                    selectionRows(tab);
                                    ImGui::EndTable();
                                }
                                ImGui::EndTabItem();
                            }
                            ImGui::EndTabBar();
                        }
                        if (!ownToggle.first.empty()) {
                            if (toggleOwn(ownToggle.first, ownToggle.second)) reloadNeeded = true;
                            previewOf.clear();
                            settingsChanged = true;
                        }
                        if (changed || rebuild) {
                            if (commitEdit(shownBefore, params)) reloadNeeded = true;
                            settingsChanged = true;
                        }
                        if (reloadNeeded && (swe1rModel >= 0 || menuScene)) {
                            loadSwe1r(menuScene ? swe1r::NoTrack : swe1rModel);
                            settingsChanged = true;
                        }
                    }
                    ImGui::SeparatorText("All textures");
                    ImGui::SetNextItemWidth(16.0f * ImGui::GetFontSize());
                    if (ImGui::Combo("Show", &materialView, "The path traced picture\0Albedo\0Roughness\0Metallic\0Emission\0Height\0Normals\0"))
                        settingsChanged = true;
                    ImGui::SetItemTooltip("One of the materials' maps instead of the picture, unlit");
                    ImGui::Text("%zu glowing, %zu set textures",
                                size_t(std::count_if(materialTable.begin(), materialTable.end(), [](const auto& e) { return e.second.glows(); })),
                                materialTable.size());
                    ImGui::SameLine();
                    ImGui::BeginDisabled(!materialSaveBlocked.empty());
                    const bool saveClicked = ImGui::Button("Save");
                    ImGui::EndDisabled();
                    if (!materialSaveBlocked.empty())
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.6f, 0.3f, 1.0f)), ImGui::TextWrapped("Not saving: %s", materialSaveBlocked.c_str()), ImGui::PopStyleColor();
                    if (saveClicked) {
                        bool saved = material::save(materialPath, materialTable, materialUses, materialPresets);
                        std::printf("SWE1R: %s %s\n", saved ? "saved" : "could not save", materialPath.c_str());
                        if (saved) {
                            materialUnsaved = false;
                            savedTable = materialTable;
                            savedUses = materialUses;
                            savedPresets = materialPresets;
                        }
                    }
                    ImGui::SetItemTooltip("Writes every texture's settings (all tracks, not only the one picked) to %s", materialPath.c_str());
                    if (materialUnsaved) {
                        ImGui::SameLine();
                        if (edited.empty() && !(materialPresets == savedPresets)) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "presets changed, not saved");
                        else if (edited.empty()) ImGui::TextDisabled("as saved");
                        else ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%zu textures changed, not saved (marked *)", edited.size());
                    }
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Debug", nullptr, openTab("Debug"))) {
                    shownTab = "Debug";
                    if (ImGui::Checkbox("Control channel (MCP)", &controlChannel)) {
                        settingsChanged = true;
                        if (controlChannel && !control.running()) control.start(uint16_t(DefaultControlPort));
                        else if (!controlChannel && control.running()) control.stop();
                    }
                    ImGui::SetItemTooltip("Lets tools (an MCP server, tools/ep1retraced_control.py) look at and drive this EP1ReTraced: "
                                          "127.0.0.1:%d, this machine only; remembered", DefaultControlPort);
                    if (control.running()) ImGui::TextDisabled("Listening on 127.0.0.1:%d", DefaultControlPort);
                    ImGui::SeparatorText("GPU timings");
                    for (int i = 0; i < Renderer::TimerCount; ++i) {
                        ImGui::Text("%-12s %6.2f ms", Renderer::timerName(i), gpuMs[i]);
                    }
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Recording", nullptr, openTab("Recording"))) {
                    shownTab = "Recording";
                    // Video recordings: what EP1ReTraced shows (before its own UI), into Videos\EP1ReTraced.
                    const bool hdrNow = pictureOut ? (pictureLink.block() && pictureLink.block()->colorFormat == 10u) : gpu.hdrActive;
                    Recorder::Settings& r = recordSettings;
                    if (recorder.recording()) {
                        const int total = int(recorder.seconds());
                        if (ImGui::Button(pictureOut ? "Stop  [Alt+R]" : "Stop  [R]")) toggleRecording();
                        ImGui::SameLine();
                        ImGui::Text("%d:%02d   %.1f MB   %llu frames%s   %ux%u %s", total / 60, total % 60, double(recorder.bytes()) / 1048576.0,
                                    (unsigned long long)recorder.frames(),
                                    recorder.dropped() ? (" (" + std::to_string(recorder.dropped()) + " left out)").c_str() : "",
                                    recorder.size().width, recorder.size().height, recorder.hdr() ? "HDR" : "SDR");
                        if (recorder.hasAudio()) ImGui::TextDisabled("With the game's sound");
                        if (recorderOriginal.recording())
                            ImGui::TextDisabled("And the original game: %.1f MB, %llu frames%s", double(recorderOriginal.bytes()) / 1048576.0,
                                                (unsigned long long)recorderOriginal.frames(),
                                                recorderOriginal.dropped() ? (" (" + std::to_string(recorderOriginal.dropped()) + " left out)").c_str() : "");
                    } else {
                        ImGui::BeginDisabled(!recorderReady || (!gpu.encodeH264 && !gpu.encodeH265 && !gpu.encodeAV1));
                        if (ImGui::Button(pictureOut ? "Record  [Alt+R]" : "Record  [R]")) toggleRecording();
                        ImGui::EndDisabled();
                        if (!gpu.encodeH264 && !gpu.encodeH265 && !gpu.encodeAV1) {
                            ImGui::SameLine();
                            ImGui::TextDisabled("This GPU's driver has no Vulkan Video encoding");
                        }
                    }
                    if (!recorder.message().empty()) ImGui::TextWrapped("%s", recorder.message().c_str());
                    if (!recorderOriginal.message().empty()) ImGui::TextWrapped("%s", recorderOriginal.message().c_str());
                    const std::string folderText = Recorder::folder().string();
                    ImGui::TextDisabled("Into %s", folderText.c_str());
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Open")) {
                        std::error_code ignored;
                        std::filesystem::create_directories(Recorder::folder(), ignored);
                        std::string url = "file:///" + std::string(reinterpret_cast<const char*>(Recorder::folder().u8string().c_str()));
                        std::replace(url.begin(), url.end(), '\\', '/');
                        openOutside(url);
                    }
                    ImGui::BeginDisabled(recorder.recording());
                    if (recorder.recording()) ImGui::TextDisabled("(the settings apply to the next recording)");

                    ImGui::SeparatorText("Video");
                    // Codec: the ones the GPU encodes as things are (H.264: no HDR; 4:4:4 not in AV1).
                    const VideoCodec codecs[3] = {VideoCodec::H265, VideoCodec::H264, VideoCodec::AV1};
                    if (ImGui::BeginCombo("Codec", VideoEncoder::codecName(r.codec))) {
                        for (VideoCodec c : codecs) {
                            const bool can = VideoEncoder::available(gpu, c, hdrNow, false);
                            std::string label = VideoEncoder::codecName(c);
                            if (!can) label += hdrNow && c == VideoCodec::H264 ? "  (SDR only)" : "  (not on this GPU)";
                            if (ImGui::Selectable(label.c_str(), r.codec == c, can ? 0 : ImGuiSelectableFlags_Disabled)) r.codec = c;
                        }
                        ImGui::EndCombo();
                    }
                    ImGui::SetItemTooltip("H.265: the best all round; H.264: plays everywhere (SDR only); AV1: the smallest files, newer players");
                    const bool can444 = VideoEncoder::available(gpu, r.codec, hdrNow, true);
                    int chroma = r.chroma444 && can444 ? 1 : 0;
                    ImGui::TextUnformatted("Chroma");
                    ImGui::SameLine();
                    if (ImGui::RadioButton("4:2:0", chroma == 0)) r.chroma444 = false;
                    ImGui::SameLine();
                    ImGui::BeginDisabled(!can444);
                    if (ImGui::RadioButton("4:4:4", chroma == 1)) r.chroma444 = true;
                    ImGui::EndDisabled();
                    ImGui::SetItemTooltip("Full colour resolution (sharper coloured edges, text); H.264 and H.265 only. Many players and "
                                          "phones cannot play it: 4:2:0 plays everywhere");
                    // Size: the output's, or a height in its shape.
                    const VkExtent2D outputSize = pictureOut ? pictureLink.captureExtent() : renderer.displayExtent();
                    const int heights[] = {0, 720, 1080, 1440, 2160};
                    const std::string nativeLabel = outputSize.width ? "The output's (" + std::to_string(outputSize.width) + "x" +
                                                                           std::to_string(outputSize.height) + ")"
                                                                     : std::string("The output's");
                    auto heightLabel = [&](int h) { return h == 0 ? nativeLabel : std::to_string(h) + "p"; };
                    if (ImGui::BeginCombo("Size", heightLabel(r.height).c_str())) {
                        for (int h : heights)
                            if (ImGui::Selectable(heightLabel(h).c_str(), r.height == h)) r.height = h;
                        ImGui::EndCombo();
                    }
                    ImGui::SetItemTooltip("A height in the output's shape (scaled on the GPU)");
                    int fps = int(r.fps);
                    if (ImGui::InputInt("Frame rate", &fps, 1, 10)) r.fps = uint32_t(std::clamp(fps, 1, 480));
                    ImGui::SameLine();
                    if (ImGui::SmallButton("30")) r.fps = 30;
                    ImGui::SameLine();
                    if (ImGui::SmallButton("60")) r.fps = 60;
                    ImGui::SameLine();
                    if (ImGui::SmallButton("120")) r.fps = 120;
                    if (ImGui::RadioButton("Fixed", !r.variableRate)) r.variableRate = false;
                    ImGui::SetItemTooltip("Exactly that many frames a second (frames repeated or left out): what editors like");
                    ImGui::SameLine();
                    if (ImGui::RadioButton("Variable (up to it)", r.variableRate)) r.variableRate = true;
                    ImGui::SetItemTooltip("Each frame at the time it was shown, at most that many a second");
                    if (!pictureOut) {
                        ImGui::BeginDisabled(r.variableRate);
                        ImGui::Checkbox("Lock time to the video", &r.lockTime);
                        ImGui::SetItemTooltip("Fixed rate: each frame EP1ReTraced renders is one frame of the video, 1/fps of time "
                                              "later (camera, animation, sky): perfectly smooth, the view slowing down while "
                                              "EP1ReTraced is slower than the frame rate. Off: real time, frames repeated when late");
                        ImGui::EndDisabled();
                    }
                    // (the encoder's own limit: the sliders stop there)
                    const uint64_t encoderMax = VideoEncoder::maxBitrate(gpu, r.codec, hdrNow, r.chroma444 && can444);
                    const float topMbps = encoderMax ? float(double(encoderMax) / 1e6) : 400.0f;
                    ImGui::BeginDisabled(r.rate == VideoEncoder::Config::Rate::ConstantQp);
                    ImGui::SliderFloat("Bitrate", &r.bitrateMbps, 2.0f, topMbps, "%.0f Mbit/s", ImGuiSliderFlags_Logarithmic);
                    r.bitrateMbps = std::min(r.bitrateMbps, topMbps);
                    ImGui::EndDisabled();
                    if (encoderMax) ImGui::SetItemTooltip("This GPU's encoder goes up to %.0f Mbit/s", topMbps);
                    ImGui::Text("Colour: %s", hdrNow ? "HDR10 (BT.2020 PQ, 10-bit), as the output" : "SDR (BT.709, 8-bit), as the output");
                    if (pictureOut) ImGui::Checkbox("The game's sound", &r.gameAudio);
                    else ImGui::TextDisabled("Sound: only inside the game (the game's)");
                    ImGui::Checkbox("The original game too (a second file)", &r.withOriginal);
                    ImGui::SetItemTooltip("Records the game's own picture at the same time, as <name>_original.mp4 beside "
                                          "<name>.mp4: the same moments, the same length, the same settings, to compare "
                                          "afterwards. Inside the game with its camera, the game then draws its own picture "
                                          "too in every frame (as for the comparison wipe). Elsewhere (on its own, a replay, flying about) the game's look "
                                          "as EP1ReTraced draws it");

                    ImGui::SeparatorText("Advanced");
                    const char* rates[] = {"VBR (average, with a peak)", "CBR (constant)", "Constant QP (quality, any size)"};
                    int rate = int(r.rate);
                    if (ImGui::Combo("Rate control", &rate, rates, 3)) r.rate = VideoEncoder::Config::Rate(rate);
                    ImGui::BeginDisabled(r.rate != VideoEncoder::Config::Rate::VBR);
                    ImGui::SliderFloat("Peak bitrate", &r.maxBitrateMbps, 2.0f, topMbps, "%.0f Mbit/s", ImGuiSliderFlags_Logarithmic);
                    r.maxBitrateMbps = std::min(r.maxBitrateMbps, topMbps);
                    ImGui::EndDisabled();
                    ImGui::BeginDisabled(r.rate != VideoEncoder::Config::Rate::ConstantQp);
                    int qp = int(r.qp);
                    const int qpMax = r.codec == VideoCodec::AV1 ? 255 : 51;
                    if (ImGui::SliderInt(r.codec == VideoCodec::AV1 ? "Q index" : "QP", &qp, 0, qpMax)) r.qp = uint32_t(qp);
                    ImGui::SetItemTooltip("Lower: better and larger (H.264 / H.265 about 18-24 looks clean; AV1 its q index, about 60-120)");
                    ImGui::EndDisabled();
                    ImGui::SliderFloat("Key frame every", &r.keyFrameSeconds, 0.5f, 10.0f, "%.1f s");
                    ImGui::SetItemTooltip("How far apart the frames a player or an editor can jump to are");
                    const uint32_t levels = VideoEncoder::qualityLevels(gpu, r.codec, hdrNow, r.chroma444 && can444);
                    int quality = int(r.qualityLevel);
                    ImGui::BeginDisabled(levels <= 1);
                    if (ImGui::SliderInt("Encoder quality level", &quality, 0, int(std::max(levels, 1u)) - 1)) r.qualityLevel = uint32_t(quality);
                    ImGui::EndDisabled();
                    ImGui::SetItemTooltip("The driver's own presets (0: its default; higher: usually faster, a little worse)");
                    const char* tunings[] = {"Default", "High quality", "Low latency", "Ultra low latency", "Lossless"};
                    int tuning = int(r.tuning);
                    if (ImGui::Combo("Tuning", &tuning, tunings, 5)) r.tuning = VideoEncoder::Config::Tuning(tuning);
                    ImGui::SetItemTooltip("What the encoder favours (not every driver takes every one: then its default)");
                    int buffer = int(r.bufferMs);
                    if (ImGui::SliderInt("Rate buffer", &buffer, 100, 4000, "%d ms")) r.bufferMs = uint32_t(buffer);
                    ImGui::SetItemTooltip("How long the rate control may average over (longer: steadier quality, bigger peaks)");
                    const uint32_t audioRates[] = {96000, 128000, 160000, 192000};
                    if (ImGui::BeginCombo("Sound bitrate", (std::to_string(r.audioBitrate / 1000) + " kbit/s AAC").c_str())) {
                        for (uint32_t a : audioRates)
                            if (ImGui::Selectable((std::to_string(a / 1000) + " kbit/s AAC").c_str(), r.audioBitrate == a)) r.audioBitrate = a;
                        ImGui::EndCombo();
                    }
                    ImGui::EndDisabled();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Keys", nullptr, openTab("Keys"))) {
                    shownTab = "Keys";
                    if (pictureOut) {
                        ImGui::Checkbox("The Alt+M hint at start", &menuHint);
                        ImGui::SetItemTooltip("At each start of the game: \"Alt+M opens EP1ReTraced's menu\" at the top for 15 seconds");
                        ImGui::Checkbox("The headlights text", &lampHint);
                        ImGui::SetItemTooltip("As each race starts: \"Lights on, F to toggle\", with the controller's button when there is one");
                    }
                    // The shortcuts: on its own as they are, inside the game with Alt ("Mod+").
                    ImGui::TextDisabled("%s", pictureOut ? "EP1ReTraced's shortcuts need Alt in the game (EP1ReTraced on its own takes them without)"
                                                         : "In the game these shortcuts need Alt (Alt+M the menu, Alt+P photo mode...)");
                    const Shortcut shortcuts[] = {
                        {"Mod+M", "This menu", true, true},
                        {"Alt held", "This menu while held, on this tab (or the tab last chosen that way): look, click in it", true, true},
                        {"Alt+click", "A texture in or out of the selection (Alt held: the selection in its colours)", true, true},
                        {"Mod+P", "Photo mode: the game pauses, the camera flies", true, false},
                        {"Mod+P", "Camera: free fly / the game's (following the game)", false, true},
                        {"Mod+I", "Save the picture (Pictures\\EP1ReTraced)", true, true},
                        {"Alt+F", "Stats in the top right corner", true, true},
                        {"Mod+R", "Video recording on / off (Videos\\EP1ReTraced)", true, true},
                        {"F", "Headlights on / off (on the controller: the left stick's click, or as set in the Controller tab)", true, true},
                        {"O", "Wipe to the original game (its own picture), and stay", true, false},
                        {"P", "Wipe to path traced (EP1ReTraced's picture), and stay", true, false},
                        {"U", "Wipe to half and half, and stay", true, false},
                        {"Mod+T", "Tag the moment in the session capture", true, false},
                        {"Mod+T", "Tag the view (tags\\tags.txt)", false, true},
                        {"Mod+L", "Session capture on / off (ep1-retraced\\captures\\*.swcap)", true, false},
                        {"Mod+L", "Keep the camera's flight, on / off (flights\\*.flight, for a video)", false, true},
                        {"WASD, E / Q", "Fly, up / down", true, true},
                        {"Mouse, wheel", "Look, fly speed", true, true},
                        {"Shift / left Ctrl held", "Fly twice as fast / half as fast", true, true},
                        {"Right button held", "Look around with the menu open", false, true},
                        {"Space, Left / Right, Home", "Replay: pause, a frame back / on (Shift: 5 s), its start", false, true},
                        {"Alt+Enter", "Fullscreen", false, true},
                        {"Esc", "Quit", false, true},
                    };
                    table("shortcuts", shortcuts, IM_ARRAYSIZE(shortcuts));
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("About", nullptr, openTab("About"))) {
                    shownTab = "About";
                    ImGui::Text("EP1ReTraced %s", tracerVersion());
                    ImGui::TextWrapped("Star Wars Episode I Racer, path traced. An unofficial fan project, not affiliated with or endorsed "
                                       "by Lucasfilm, Disney or LucasArts. It ships none of the game's files: it reads them from your copy.");
                    ImGui::Separator();
                    ImGui::TextWrapped("The game's formats: with thanks to the OpenSWE1R community's research.");
                    ImGui::TextWrapped("Built with SDL3, Dear ImGui, Vulkan Memory Allocator, vk-bootstrap, volk and NVIDIA Streamline; "
                                       "their licences are in THIRD-PARTY-NOTICES.txt beside EP1ReTraced.exe.");
                    ImGui::Separator();
                    ImGui::TextWrapped("Uses NVIDIA DLSS (Super Resolution, Ray Reconstruction, Frame Generation) and NVIDIA Reflex. "
                                       "NVIDIA, the NVIDIA logo, DLSS, GeForce RTX and NVIDIA Reflex are trademarks and/or registered "
                                       "trademarks of NVIDIA Corporation in the U.S. and other countries.");
                    ImGui::TextWrapped("Star Wars and Episode I Racer are trademarks of Lucasfilm Ltd.");
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
            // (The tab asked for shows from the next frame: this one's is the last way's.)
            if (menuFromStart && !shownTab.empty() && shownTab != "Keys" && startTab.empty()) menuFromStart = false; // (another chosen)
            if (!shownTab.empty() && !rememberedTab && !menuFromStart) (menuHeld ? heldTab : normalTab) = shownTab;
            if (rememberedTab) startTab.clear(); // (its tab not there now: not later either)
            ImGui::End();
        }
        if (!outsideUrl.empty() && (!pictureOut || pictureLink.requestDone() || SDL_GetTicks() - outsideSince > 500)) {
            SDL_OpenURL(outsideUrl.c_str());
            outsideUrl.clear();
        }
        if (menuWasOpen && !menuOpen) menuFromStart = false;
        menuWasOpen = menuOpen;
        ui.endFrame();
        {
            // This computer's settings as they are now (the menu's or the keys'): any changed kept.
            ClientSettings::Section now;
            now["dlss"] = Streamline::upscaleModeName(renderer.upscaleMode());
            now["rayReconstruction"] = renderer.rayReconstruction() ? "1" : "0";
            now["denoiser"] = denoise ? "1" : "0";
            now["vsync"] = vsync ? "1" : "0";
            now["bounces"] = std::to_string(maxBounces);
            now["relief"] = std::to_string(reliefQuality);
            now["textureFilter"] = std::to_string(renderer.textureFilter());
            now["parallaxSteps"] = std::to_string(parallaxSteps);
            now["heatHaze"] = heatHazeOn ? "1" : "0";
            now["motionBlur"] = motionBlurOn ? "1" : "0";
            {
                char amount[16];
                std::snprintf(amount, sizeof(amount), "%.2f", heatHazeAmount);
                now["heatHazeAmount"] = amount;
                std::snprintf(amount, sizeof(amount), "%.1f", motionBlurTrack);
                now["motionBlurTrackShutter"] = amount;
                std::snprintf(amount, sizeof(amount), "%.1f", motionBlurPod);
                now["motionBlurPodShutter"] = amount;
            }
            {
                char value[16];
                std::snprintf(value, sizeof(value), "%.2f", padFly.lookSpeed);
                now["padLookSpeed"] = value;
                std::snprintf(value, sizeof(value), "%.2f", padFly.smoothing);
                now["padSmoothing"] = value;
                std::snprintf(value, sizeof(value), "%.2f", padFly.curve);
                now["padCurve"] = value;
                now["padInvertY"] = padFly.invertY ? "1" : "0";
                now["padDevice"] = padFly.chosen;
                if (gameHosted) {
                    // (the game's DLL reads padThroughTracer from here when the game starts)
                    now["padThroughTracer"] = padLink.enabled ? "1" : "0";
                    std::snprintf(value, sizeof(value), "%.2f", padLink.rumbleStrength);
                    now["rumbleStrength"] = value;
                    now["triggerRumble"] = padLink.triggerRumble ? "1" : "0";
                    now["adaptiveTriggers"] = padLink.adaptiveTriggers ? "1" : "0";
                    std::snprintf(value, sizeof(value), "%.2f", padLink.brakeFeel);
                    now["padBrakeFeel"] = value;
                    now["hdHaptics"] = padLink.hdHaptics ? "1" : "0";
                    std::snprintf(value, sizeof(value), "%.2f", padLink.hapticStrength);
                    now["hapticStrength"] = value;
                    for (int a = 0; a < PadLink::Actions; ++a) now[PadLink::actionKey(a)] = padLink.bindingsText(a);
                    for (int a = 0; a < PadLink::Analogs; ++a) {
                        now[PadLink::analogKey(a)] = padLink.analogText(a);
                        std::snprintf(value, sizeof(value), "%.2f", padLink.analog[a].sensitivity);
                        now[std::string(PadLink::analogKey(a)) + "Sensitivity"] = value;
                    }
                    for (int c = 0; c < SWE1R_FFB_CATEGORIES; ++c) {
                        std::snprintf(value, sizeof(value), "%.2f", padLink.ffbGain[c]);
                        now[PadLink::ffbKey(c)] = value;
                    }
                    std::snprintf(value, sizeof(value), "%.2f", padLink.deadzone);
                    now["padDeadzone"] = value;
                    std::snprintf(value, sizeof(value), "%.2f", padLink.steerCurve);
                    now["padSteerCurve"] = value;
                    now["padSkipGameDeadzone"] = padLink.compensateGameDeadzone ? "1" : "0";
                    now["padBoostPulse"] = padLink.boostPulse ? "1" : "0";
                    std::snprintf(value, sizeof(value), "%.2f", padLink.boostPulseStrength);
                    now["padBoostPulseStrength"] = value;
                    now["ffbForceOn"] = padLink.ffbForceOn ? "1" : "0";
                }
                if (gameHosted) {
                    std::snprintf(value, sizeof(value), "%.2f", wipe.seconds);
                    now["wipeSeconds"] = value;
                    now["wipeEasing"] = std::to_string(wipe.easing);
                    now["wipeLeft"] = wipe.gameLeft ? "1" : "0";
                    now["wipeLine"] = std::to_string(wipe.divider);
                    // (not the comparison's share: each start is all path traced)
                }
                const Recorder::Settings& r = recordSettings;
                now["dataSet"] = dataSetChosen; // (both modes: on its own and inside the game)
                now["controlChannel"] = controlChannel ? "1" : "0";
                now["recCodec"] = r.codec == VideoCodec::H264 ? "h264" : r.codec == VideoCodec::AV1 ? "av1" : "h265";
                now["rec444"] = r.chroma444 ? "1" : "0";
                now["recHeight"] = std::to_string(r.height);
                now["recFps"] = std::to_string(r.fps);
                now["recVariable"] = r.variableRate ? "1" : "0";
                now["recLockTime"] = r.lockTime ? "1" : "0";
                std::snprintf(value, sizeof(value), "%.1f", r.bitrateMbps);
                now["recBitrate"] = value;
                now["recAudio"] = r.gameAudio ? "1" : "0";
                now["recOriginal"] = r.withOriginal ? "1" : "0";
                now["recRate"] = r.rate == VideoEncoder::Config::Rate::CBR ? "cbr" : r.rate == VideoEncoder::Config::Rate::ConstantQp ? "qp" : "vbr";
                std::snprintf(value, sizeof(value), "%.1f", r.maxBitrateMbps);
                now["recMaxBitrate"] = value;
                now["recQp"] = std::to_string(r.qp);
                std::snprintf(value, sizeof(value), "%.2f", r.keyFrameSeconds);
                now["recKeySeconds"] = value;
                now["recQuality"] = std::to_string(r.qualityLevel);
                now["recTuning"] = std::to_string(int(r.tuning));
                now["recBufferMs"] = std::to_string(r.bufferMs);
                now["recAudioBitrate"] = std::to_string(r.audioBitrate);
            }
            now["paperWhite"] = std::to_string(int(paperWhiteOverride));
            now["peak"] = std::to_string(int(peakOverride));
            if (gameHosted) {
                now["gamePace"] = std::to_string(gamePace);
                now["tracerShows"] = tracerShows ? "1" : "0";
                now["gameResolution"] = gameResolution;
                now["gameWindowSize"] = gameWindowSize;
                now["gameMonitor"] = gameMonitor;
                now["gameWindowed"] = gameWindowed ? "1" : "0";
                if (hostPresents) now["frameGeneration"] = wantFrameGen ? "1" : "0";
                now["gameHdr"] = gameHdr ? "1" : "0";
                now["ownSun"] = ownSun ? "1" : "0";
                now["detailedRacers"] = detailedRacers ? "1" : "0";
                now["menuAtStart"] = menuAtStart ? "1" : "0";
                now["menuHint"] = menuHint ? "1" : "0";
                now["headlightText"] = lampHint ? "1" : "0";
            } else {
                now["frameGeneration"] = wantFrameGen ? "1" : "0";
                now["hdr"] = hdrChoice < 0 ? "auto" : hdrChoice ? "1" : "0";
            }
            clientSettings.update(now);
        }

        // The track's placed lights (daylight's irradiance the scale of their power).
        if (swe1rModel >= 0 && !menuScene)
            levellights::fill(fc, levelLights, meshScene, 0.2126f * SolarIrradiance.x + 0.7152f * SolarIrradiance.y + 0.0722f * SolarIrradiance.z);
        else
            fc.levelLights[0] = 0.0f;
        {
            // The headlights: more placed lights, the last ones. Their power goes with the eye adaptation (as bright on
            // the screen whatever that is).
            if (lampOn < 0.05f) lampExposure = adaptation;
            else lampExposure += (adaptation - lampExposure) * (1.0f - std::exp(-std::min(dt, 0.25f) * 3.0f));
            lampOn += ((lampWanted ? 1.0f : 0.0f) - lampOn) * (1.0f - std::exp(-std::min(dt, 0.25f) * 15.0f));
            if (!lampWanted && lampOn < 0.02f) lampOn = 0.0f; // (off, not nearly)
            // What the path trace measures round the camera (8 rays a frame), and the fog's sky light shadowed only
            // where the camera is shut in (under 2% of those rays get out: a tunnel is 0, a canyon 5% and up, the
            // open 30%): anywhere else, no more rays than before. Eased in and out (all at once, the fog's light jumped
            // from one frame to the next at a cave's mouth).
            fc.levelLights[1] = swe1rModel >= 0 && !menuScene ? 1.0f : 0.0f;
            static bool inside = false;
            if (fc.levelLights[1] < 0.5f || renderer.openAround() > 0.04f) inside = false;
            else if (renderer.openAround() < 0.02f) inside = true;
            shutIn += ((inside ? 1.0f : 0.0f) - shutIn) * (1.0f - std::exp(-std::min(dt, 0.25f) * 2.5f));
            if (!inside && shutIn < 0.01f) shutIn = 0.0f; // (none: no more rays)
            fc.levelLights[2] = shutIn;
            fc.levelLights[3] = 0.0f; // (set below once the headlights are added)
            const size_t n = size_t(fc.levelLights[0]);
            std::vector<Headlight> spots = podHeadlights;
            if (spots.empty() && !headlightRace) {
                // The pod at the start line (no race followed), with the camera by it: on its engines' noses the same way
                // (heatSegments: from an engine's back end, half its length on behind it).
                for (size_t i = 0; i < meshScene.heatSegments.size() && spots.size() < 2; ++i) {
                    const auto& h = meshScene.heatSegments[i];
                    const Vec3 ahead{h[0] - h[3], h[1] - h[4], h[2] - h[5]};
                    if (length(ahead) < 1e-6f) continue;
                    const Vec3 dir = normalize(ahead);
                    const float on = 2.0f * length(ahead) + 0.5f * meshScene.sourceScale;
                    const Vec3 at{h[0] + dir.x * on, h[1] + dir.y * on, h[2] + dir.z * on};
                    if (std::hypot(at.x - fc.camPos[0], at.y - fc.camPos[1], at.z - fc.camPos[2]) > 80.0f * meshScene.sourceScale) continue;
                    spots.push_back({at, normalize(Vec3{dir.x, dir.y - 0.05f, dir.z})});
                }
            }
            // (no pod: one at the camera, a torch)
            if (spots.empty()) {
                const float s = meshScene.sourceScale;
                spots.push_back({Vec3{fc.camPos[0], fc.camPos[1] - 1.0f * s, fc.camPos[2]}, normalize(Vec3{fc.camForward[0], fc.camForward[1], fc.camForward[2]})});
            }
            if (spots.size() > 2) spots.resize(2);
            if (lampOn > 0.002f && n + spots.size() <= levellights::MaxLights) {
                const float s = meshScene.sourceScale;
                const float daylight = 0.2126f * SolarIrradiance.x + 0.7152f * SolarIrradiance.y + 0.0722f * SolarIrradiance.z;
                const float reach = 250.0f * s; // (nearly as bright up close as far ahead: else the near road glares, the way ahead black)
                const float intensity = darkLamp * lampOn * daylight * reach * reach / (std::max(lampExposure, 0.1f) * float(spots.size()));
                const float colour[3] = {1.0f, 0.93f, 0.82f}; // (warm)
                for (size_t i = 0; i < spots.size(); ++i) {
                    store(fc.levelLightPos[n + i], spots[i].at, 0.15f * s); // (its size; not seen)
                    store(fc.levelLightColor[n + i], Vec3{colour[0] * intensity, colour[1] * intensity, colour[2] * intensity}, 3000.0f * s); // (its reach)
                    store(fc.levelLightSpot[i], spots[i].dir, float(spots.size()));
                }
                fc.levelLights[0] = float(n + spots.size());
                fc.levelLights[3] = 1.0f + reach * reach; // (their falloff softened over that)
            }
        }
        if (swe1rModel >= 0 && heatHaze > 0.0f && heatHazeOn && heatHazeAmount > 0.0f) {
            uint32_t n = 0;
            for (const auto& h : meshScene.heatSegments) { // the start pod's engines
                if (n == 16) break;
                for (int c = 0; c < 3; ++c) fc.heatA[n][c] = h[size_t(c)], fc.heatB[n][c] = h[size_t(3 + c)];
                fc.heatA[n][3] = h[6];
                fc.heatB[n][3] = 1.0f;
                ++n;
            }
            // The exhausts nearest the camera (a race has a few hundred: the shaders take 16): each
            // a, radius, b, strength, by its distance.
            std::vector<std::pair<float, std::array<float, 8>>> nearest;
            for (const HeatSource& h : heatSources) {
                std::array<float, 12> m = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
                if (h.group > 0) {
                    if (h.group >= meshTransforms.size()) continue;
                    m = meshTransforms[h.group];
                    if (m[7] < -1e5f) continue; // put away
                }
                // Along its longest side (the flow), as long as the smoke and half as wide as it.
                float extent[3], centre[3];
                for (int c = 0; c < 3; ++c) extent[c] = h.hi[c] - h.lo[c], centre[c] = 0.5f * (h.hi[c] + h.lo[c]);
                const int along = extent[0] >= extent[1] && extent[0] >= extent[2] ? 0 : extent[1] >= extent[2] ? 1 : 2;
                float end0[3] = {centre[0], centre[1], centre[2]}, end1[3] = {centre[0], centre[1], centre[2]};
                end0[along] -= 0.5f * extent[along];
                end1[along] += 0.5f * extent[along];
                const auto a = MeshScene::place(m, end0), b = MeshScene::place(m, end1);
                float side[3] = {0, 0, 0};
                const int across = along == 0 ? (extent[1] >= extent[2] ? 1 : 2) : along == 1 ? (extent[0] >= extent[2] ? 0 : 2) : (extent[0] >= extent[1] ? 0 : 1);
                side[across] = extent[across];
                const float width = std::sqrt(std::pow(m[0] * side[0] + m[1] * side[1] + m[2] * side[2], 2.0f) +
                                              std::pow(m[4] * side[0] + m[5] * side[1] + m[6] * side[2], 2.0f) +
                                              std::pow(m[8] * side[0] + m[9] * side[1] + m[10] * side[2], 2.0f));
                const float span = std::sqrt((b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]) + (b[2] - a[2]) * (b[2] - a[2]));
                const float radius = 0.5f * std::max(width, 0.1f * span);
                if (radius < 1e-4f) continue;
                // As strong as the smoke is opaque, where the game animates it (the throttle).
                float strength = 1.0f;
                if (h.material < meshScene.materials.size() && meshScene.materials[h.material].tint)
                    strength = float(meshScene.materials[h.material].tint >> 24) / 255.0f;
                if (strength <= 0.01f) continue;
                float d2 = 0.0f;
                for (int c = 0; c < 3; ++c) d2 += std::pow(0.5f * (a[size_t(c)] + b[size_t(c)]) - fc.camPos[c], 2.0f);
                nearest.push_back({d2, {a[0], a[1], a[2], radius, b[0], b[1], b[2], strength}});
            }
            const size_t room = 16 - n;
            if (nearest.size() > room)
                std::partial_sort(nearest.begin(), nearest.begin() + std::ptrdiff_t(room), nearest.end(),
                                  [](const auto& x, const auto& y) { return x.first < y.first; });
            for (size_t i = 0; i < std::min(nearest.size(), room); ++i, ++n) {
                const auto& s = nearest[i].second;
                for (int c = 0; c < 4; ++c) fc.heatA[n][c] = s[size_t(c)], fc.heatB[n][c] = s[size_t(4 + c)];
            }
            fc.heat[0] = float(n);
            fc.heat[1] = 0.003f * heatHaze * heatHazeAmount; // (the track's, times this computer's setting)
            fc.heat[2] = heatSpeed;
            fc.heat[3] = 0.05f;
        }
        ui.flushThumbnails(); // (the selection strip's pictures made this frame)
        {
            // The textures shown in their colours: the one hovered in the editor, and while Ctrl is
            // held (an Alt+click adds or takes out) every selected one. Their materials flagged with
            // their colour (the shader paints them); again when that changes or the scene is made again.
            std::set<int> shown;
            if (hoveredTexture >= 0) shown.insert(hoveredTexture);
            if (ctrlHeld() && !editLights) shown.insert(textureSelection.begin(), textureSelection.end()); // (not while placing lights)
            static std::set<int> shownBefore;
            static const void* shownScene = nullptr;
            if (shown != shownBefore || shownScene != meshScene.materials.data()) {
                constexpr uint32_t colourBits = 0x3FFFFu << 12; // (6 bits each: red, green, blue; bits 30 and up are others)
                for (size_t m = 0; m < meshScene.materials.size(); ++m) {
                    uint32_t& flags = meshScene.materials[m].flags;
                    flags &= ~(uint32_t(MeshHighlight) | colourBits);
                    const int texture = m < meshScene.materialTextures.size() ? meshScene.materialTextures[m] : -1;
                    if (!shown.count(texture)) continue;
                    const ImVec4 c = textureColour(texture);
                    auto bits = [](float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 63.0f + 0.5f); };
                    flags |= MeshHighlight | bits(c.x) << 12 | bits(c.y) << 18 | bits(c.z) << 24;
                }
                renderer.updateMeshMaterials(meshScene, 0, 0);
                shownBefore = shown;
                shownScene = meshScene.materials.data();
                settingsChanged = true;
            }
        }
        fc.materialLook[0] = roughnessScale;
        fc.materialLook[1] = metallicScale;
        fc.materialLook[2] = emissionScale;
        fc.materialLook[3] = float(materialView);
        fc.quality[0] = uint32_t(reliefQuality);
        fc.quality[1] = uint32_t(parallaxSteps);
        {
            // The shutter's time over the time the frame's motion covers (this frame's step; inside the
            // game the game's frame): the share of that motion to blur along.
            const float reference = recorder.recording() && !recordSettings.variableRate ? float(std::max(recordSettings.fps, 1u)) : 60.0f;
            float motionSeconds = dt;
            if (pictureOut && pictureLink.block() && pictureLink.block()->gameFrameMs > 0.0f)
                motionSeconds = pictureLink.block()->gameFrameMs * 0.001f;
            const float perDegree = motionSeconds > 1e-5f ? 1.0f / (360.0f * reference * motionSeconds) : 0.0f;
            fc.motionBlur[0] = motionBlurOn ? std::min(motionBlurTrack * perDegree, 4.0f) : 0.0f; // (both 0: the pass does nothing)
            fc.motionBlur[1] = motionBlurOn ? std::min(motionBlurPod * perDegree, 4.0f) : 0.0f;
        }
        fc.glare[0] = glareStrength;
        fc.glare[1] = glareThreshold;
        fc.glare[2] = std::round(std::clamp(glareSize, 1.0f, 8.0f));
        fc.glare[3] = std::clamp(sunThroughFog, 0.0f, 1.0f);
        fc.streak[0] = streakStrength;
        fc.streak[1] = streakLength;
        fc.streak[2] = std::round(std::clamp(streakPoints, 2.0f, 12.0f));
        fc.streak[3] = streakAngle * DegToRad;
        auto recordUi = [&](VkCommandBuffer cmd, VkImageView layer, VkExtent2D extent) { ui.record(cmd, layer, extent); };
        {
            if (movie.active()) movie.prepare();
            if (!renderer.drawFrame(fc, recordUi)) needsResize = true;
            classicRecorded = (uint32_t(fc.classic[3]) & 2u) != 0;
            if (movie.active()) {
                std::string answer;
                if (movie.advance(recorder, recordSource(), answer)) {
                    renderer.setOverFrame({});
                    control.reply(answer);
                }
            } else if (recorder.recording() && !pictureOut) {
                // (time locked: the video's own clock, one frame each; else the real one)
                static int64_t lockedClockUs = 0;
                if (recorder.frames() == 0) lockedClockUs = 0;
                const int64_t frameUs = timeLocked ? lockedClockUs : int64_t(SDL_GetTicksNS() / 1000);
                if (timeLocked) lockedClockUs += 1000000 / int64_t(std::max(recordSettings.fps, 1u));
                const Recorder::Source source = recordSource();
                recorder.frame(source, frameUs);
                // The second file: the classic picture drawn with it.
                if (originalPending && classicRecorded) startOriginal(classicSource(source.mode), recordAudioPid);
                if (recorderOriginal.recording() && classicRecorded) recorderOriginal.frame(classicSource(source.mode), frameUs);
            }
            if (pictureOut && pictureTest) {
                // Hue going round every three seconds.
                const float t = float(SDL_GetTicks() % 3000) / 3000.0f * 6.2831853f;
                const float rgba[4] = {0.5f + 0.5f * std::cos(t), 0.5f + 0.5f * std::cos(t - 2.0944f),
                                       0.5f + 0.5f * std::cos(t + 2.0944f), 1.0f};
                pictureLink.publishColor(gpu, rgba);
            } else if (pictureOut) {
                swe1r::PictureLink::Picture picture;
                picture.overlay = renderer.uiImage().image;
                picture.overlayExtent = renderer.uiImage().extent;
                picture.color = renderer.displayedImage().image;
                picture.colorExtent = renderer.displayedImage().extent;
                if (swe1rModel >= 0 || menuScene) { // the scene's depth, for the game's own 3D in front of it
                    picture.depth = renderer.depthImage().image;
                    picture.depthExtent = renderer.depthImage().extent;
                    picture.depthParams[0] = Renderer::DepthA;
                    picture.depthParams[1] = Renderer::DepthNear;
                    picture.depthParams[2] = meshScene.sourceScale;
                }
                // The game frame whose state it is made from (its pacing measured by the DLL).
                if (!replayFollowsHost) {
                    pictureFrameMade = gameLink.live() ? gameLink.state().frame + 1 : 0u;
                    pictureLink.setPictureFrame(pictureFrameMade);
                }
                pictureLink.publish(gpu, picture);
            }
        }
        if (pictureOut && !hostPresents) serveGameFrames(); // (showing them: as they come, above)
        recorder.poll();
        recorderOriginal.poll();
        // (one stopped on its own, a full disk, HDR switched: the other with it)
        if (recordBoth && !recordPending && !originalPending && recorder.recording() != recorderOriginal.recording()) {
            recorder.stop();
            recorderOriginal.stop();
        }
        if (startRecording && totalFrames == 10) {
            startRecording = false;
            Recorder::Settings saved = recordSettings;
            if (!recordCodecArg.empty())
                recordSettings.codec = recordCodecArg == "h264" ? VideoCodec::H264 : recordCodecArg == "av1" ? VideoCodec::AV1 : VideoCodec::H265;
            if (record444Arg) recordSettings.chroma444 = true;
            if (recordQpArg >= 0) recordSettings.rate = VideoEncoder::Config::Rate::ConstantQp, recordSettings.qp = uint32_t(recordQpArg);
            toggleRecording();
            recordSettings = saved; // (not kept)
        }

        if (control.running()) {
            // The control channel (--control): one command at a time, answered when done (see control.h, ep1retraced_mcp.py).
            static std::string pending;     // a command that takes frames (a screenshot after the picture settles)
            static uint64_t pendingUntil = 0;
            static std::string pendingPath;
            const uint64_t now = SDL_GetTicksNS();
            // A command's words: split at spaces, but a word in double quotes keeps its spaces (a preset's
            // name: preset "Ando Floor" set {...}, link "Ando Floor" 1629 1630).
            auto nextWord = [](const std::string& s, size_t& at, std::string* word) {
                at = s.find_first_not_of(' ', at);
                if (at == std::string::npos) return at = s.size(), false;
                size_t end;
                if (s[at] == '"') {
                    end = s.find('"', at + 1);
                    if (word) *word = s.substr(at + 1, (end == std::string::npos ? s.size() : end) - at - 1);
                    end = end == std::string::npos ? s.size() : end + 1;
                } else {
                    end = s.find_first_of(' ', at);
                    if (end == std::string::npos) end = s.size();
                    if (word) *word = s.substr(at, end - at);
                }
                at = end;
                return true;
            };
            auto words = [&](const std::string& s) {
                std::vector<std::string> w;
                size_t at = 0;
                for (std::string x; nextWord(s, at, &x);) w.push_back(x);
                return w;
            };
            auto rest = [&](const std::string& s, size_t skip) { // the text after the first `skip` words
                size_t at = 0;
                for (size_t i = 0; i < skip; ++i)
                    if (!nextWord(s, at, nullptr)) return std::string();
                at = s.find_first_not_of(' ', at);
                return at == std::string::npos ? std::string() : s.substr(at);
            };
            auto ints = [](const std::string& list) { // "1,2,3" or "1 2 3"
                std::set<int> out;
                for (const char* p = list.c_str(); *p;) {
                    char* end = nullptr;
                    const long v = std::strtol(p, &end, 10);
                    if (end == p) { ++p; continue; }
                    out.insert(int(v));
                    p = end;
                }
                return out;
            };
            auto oneLine = [](std::string s) {
                std::string out;
                bool space = false;
                for (char ch : s) {
                    if (ch == '\n' || ch == '\r' || ch == ' ' || ch == '\t') { space = true; continue; }
                    if (space && !out.empty()) out += ' ';
                    space = false;
                    out += ch;
                }
                return out;
            };
            // The texture seen through a point of the picture (0..1 across, 0..1 down).
            auto textureAt = [&](float x, float y) {
                float origin[3], dir[3];
                flyCamera.ray(x * 2.0f - 1.0f, 1.0f - y * 2.0f, aspect, origin, dir);
                return pickMeshTexture({origin[0], origin[1], origin[2]}, {dir[0], dir[1], dir[2]});
            };
        nextCommand:
            std::string movieCommand;
            if (movie.active() && !movie.command(movieCommand)) {
                // (answered when it is done; the track of its next shot here)
                int model = -1, pod = -1;
                if (movie.wantsTrack(model, pod)) {
                    lookModel = -1; // (its look as saved: the shot before may have changed it)
                    swe1rPod = std::clamp(pod, -1, int(swe1rRacers.size()) - 1);
                    if (!loadSwe1r(model)) std::printf("Movie: track %d did not load\n", model);
                    movie.trackLoaded();
                    if (cameraMode != CameraMode::Free) setCamera(CameraMode::Free);
                    renderer.resetHistory();
                    if (const std::array<float, 7>* c = movie.camera()) {
                        flyCamera.lookAt(Vec3{(*c)[0], (*c)[1], (*c)[2]}, Vec3{(*c)[3], (*c)[4], (*c)[5]});
                        flyCamera.fovDeg = (*c)[6];
                    }
                }
            } else if (film.file) {
                // (answered when it is done)
            } else if (!pending.empty() && movieCommand.empty()) {
                if (now >= pendingUntil) {
                    const bool ok = renderer.saveScreenshot(pendingPath.c_str());
                    control.reply(ok ? "ok " + pendingPath : "error could not save " + pendingPath);
                    pending.clear();
                }
            } else if (std::string command = movieCommand; !command.empty() || control.take(command)) {
                const std::vector<std::string> w = words(command);
                const std::string op = w.empty() ? "" : w[0];
                std::string answer = "ok";
                if (op == "ping") {
                    answer = "ok EP1ReTraced " + std::string(tracerVersion());
                } else if (op == "load" && w.size() >= 2) {
                    const int model = std::atoi(w[1].c_str());
                    if (!loadSwe1r(model)) answer = "error the track did not load";
                    else {
                        const char* name = swe1r::trackName(model);
                        answer = "ok " + std::to_string(model) + " " + (name ? name : "") + " | triangles " +
                                 std::to_string(meshScene.triangleCount()) + " | views " + std::to_string(meshScene.lapViews.size()) +
                                 " | planet " + std::to_string(planetOf(model));
                        // Its heights (scene units): lowest and highest (the height fog's base is the lowest), and
                        // where each lap view looks (the race line's).
                        char heights[64];
                        std::snprintf(heights, sizeof(heights), " | heights %.2f %.2f | line", meshMin[1], meshMax[1]);
                        answer += heights;
                        for (const auto& l : meshScene.lapViews) {
                            std::snprintf(heights, sizeof(heights), " %.2f", l[4]);
                            answer += heights;
                        }
                        // The game's own fog there: its colour, and where it is whole (game units).
                        std::snprintf(heights, sizeof(heights), " | fog %06X %.0f", meshScene.gameFogColour, meshScene.gameFogEnd);
                        answer += heights;
                        if (meshScene.hasStartView) viewStart();
                    }
                } else if (op == "pod") {
                    // pod <n>: the racer whose pod sits at the start (-1 none), the track loaded again; alone: which.
                    if (w.size() >= 2 && swe1rModel >= 0) {
                        swe1rPod = std::clamp(std::atoi(w[1].c_str()), -1, int(swe1rRacers.size()) - 1);
                        if (!loadSwe1r(swe1rModel)) answer = "error the track did not load";
                        else if (meshScene.hasStartView) viewStart();
                    }
                    if (answer.rfind("error", 0) != 0)
                        answer = "ok " + std::to_string(swe1rPod) + " " + (swe1rPod >= 0 ? swe1rRacers[size_t(swe1rPod)].name : "none") +
                                 " | of " + std::to_string(swe1rRacers.size());
                } else if (op == "view" && w.size() >= 2) {
                    const int v = std::atoi(w[1].c_str());
                    if (w[1] == "start") viewStart();
                    else if (v < 0 || v >= int(meshScene.lapViews.size())) answer = "error no such view";
                    else {
                        const auto& l = meshScene.lapViews[size_t(v)];
                        if (cameraMode != CameraMode::Free) setCamera(CameraMode::Free);
                        flyCamera.lookAt(Vec3{l[0], l[1], l[2]}, Vec3{l[3], l[4], l[5]});
                        renderer.resetHistory();
                    }
                } else if (op == "lap" && w.size() >= 2) {
                    // lap <0..63>: along the race line, where the chase camera would be.
                    const int v = std::atoi(w[1].c_str());
                    if (v < 0 || v >= int(meshScene.lapLine.size())) answer = "error no such place on the lap";
                    else {
                        const auto& l = meshScene.lapLine[size_t(v)];
                        if (cameraMode != CameraMode::Free) setCamera(CameraMode::Free);
                        flyCamera.lookAt(Vec3{l[0], l[1], l[2]}, Vec3{l[3], l[4], l[5]});
                        renderer.resetHistory();
                    }
                } else if (op == "find" && w.size() >= 2) {
                    // find <texture> [n]: the camera on the texture's n-th biggest triangle (0 the biggest), looking
                    // at it from its front, as far as it is big.
                    const int texture = std::atoi(w[1].c_str());
                    const size_t n = w.size() >= 3 ? size_t(std::max(0, std::atoi(w[2].c_str()))) : 0;
                    std::vector<std::pair<float, uint32_t>> found; // (area, triangle)
                    auto corner = [&](uint32_t t, int k) {
                        const float* p = meshScene.vertices[meshScene.indices[t * 3 + k]].position;
                        return Vec3{p[0], p[1], p[2]};
                    };
                    for (uint32_t t = 0; t < meshScene.triangleCount(); ++t) {
                        if (meshScene.materialTextures[meshScene.triangleMaterials[t]] != texture) continue;
                        const Vec3 a = corner(t, 0), b = corner(t, 1), c = corner(t, 2);
                        const Vec3 e1{b.x - a.x, b.y - a.y, b.z - a.z}, e2{c.x - a.x, c.y - a.y, c.z - a.z};
                        const Vec3 x{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
                        found.emplace_back(0.5f * std::sqrt(x.x * x.x + x.y * x.y + x.z * x.z), t);
                    }
                    std::sort(found.begin(), found.end(), [](const auto& p, const auto& q) { return p.first > q.first; });
                    if (n >= found.size()) {
                        answer = "error " + std::to_string(found.size()) + " triangles of that texture";
                    } else {
                        const uint32_t t = found[n].second;
                        const Vec3 a = corner(t, 0), b = corner(t, 1), c = corner(t, 2);
                        const Vec3 mid{(a.x + b.x + c.x) / 3.0f, (a.y + b.y + c.y) / 3.0f, (a.z + b.z + c.z) / 3.0f};
                        const Vec3 e1{b.x - a.x, b.y - a.y, b.z - a.z}, e2{c.x - a.x, c.y - a.y, c.z - a.z};
                        Vec3 nrm{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
                        const float len = std::max(std::sqrt(nrm.x * nrm.x + nrm.y * nrm.y + nrm.z * nrm.z), 1e-9f);
                        nrm = Vec3{nrm.x / len, nrm.y / len, nrm.z / len};
                        const float d = std::clamp(3.0f * std::sqrt(found[n].first), 3.0f, 60.0f);
                        const Vec3 eye{mid.x + nrm.x * d, mid.y + nrm.y * d + 0.2f * d, mid.z + nrm.z * d};
                        if (cameraMode != CameraMode::Free) setCamera(CameraMode::Free);
                        flyCamera.lookAt(eye, mid);
                        renderer.resetHistory();
                        char text[160];
                        std::snprintf(text, sizeof(text), "ok %zu triangles | area %.2f | at %.2f %.2f %.2f | normal %.2f %.2f %.2f",
                                      found.size(), found[n].first, mid.x, mid.y, mid.z, nrm.x, nrm.y, nrm.z);
                        answer = text;
                    }
                } else if (op == "camera") {
                    if (w.size() >= 7) {
                        if (cameraMode != CameraMode::Free) setCamera(CameraMode::Free);
                        float f[6];
                        for (int i = 0; i < 6; ++i) f[i] = float(std::atof(w[size_t(i) + 1].c_str()));
                        flyCamera.lookAt(Vec3{f[0], f[1], f[2]}, Vec3{f[3], f[4], f[5]});
                        if (w.size() >= 8) flyCamera.fovDeg = std::clamp(float(std::atof(w[7].c_str())), 5.0f, 170.0f);
                        renderer.resetHistory();
                    }
                    const Vec3 e = flyCamera.eye, l = flyCamera.eye + flyCamera.forward();
                    char text[160];
                    std::snprintf(text, sizeof(text), "ok %.2f %.2f %.2f %.2f %.2f %.2f %.1f", e.x, e.y, e.z, l.x, l.y, l.z, flyCamera.fovDeg);
                    answer = text;
                } else if ((op == "filmreplay" || op == "film") && !toolStarted) {
                    answer = "error films are written only by an EP1ReTraced started with --control";
                } else if (op == "filmreplay" && w.size() >= 8) {
                    // filmreplay <file or pipe> <frames> <fps> <preroll> <seconds into the recording> <speed> <smooth>
                    Film f;
                    f.replayed = true;
                    f.count = std::atoi(w[2].c_str());
                    f.fps = float(std::atof(w[3].c_str()));
                    f.frame = -std::max(std::atoi(w[4].c_str()), 1);
                    f.start = std::atof(w[5].c_str());
                    f.speed = std::atof(w[6].c_str());
                    f.smooth = std::atof(w[7].c_str());
                    if (!replaying || !replay.hasCamera()) answer = "error no recording with photo mode's camera is open (--swe1r-replay)";
                    else if (f.count < 1 || f.fps < 1.0f) answer = "error frames, fps?";
                    else if (film.file) answer = "error one is being written";
                    else if ((f.file = std::fopen(w[1].c_str(), "wb")) == nullptr) answer = "error cannot write " + w[1];
                    else {
                        film = std::move(f);
                        answer.clear(); // (answered at its end)
                    }
                } else if (op == "movie" && w.size() >= 3) {
                    // movie <script> <the video's file>: src/movie.h.
                    std::string error;
                    if (!toolStarted) error = "movies are made only by an EP1ReTraced started with --control";
                    else if (recorder.recording()) error = "a recording is running";
                    else if (movie.start(gpu, std::string(SDL_GetBasePath()) + "shaders", w[1], w[2], renderer.hudlessImage(), renderer.displayedImage(),
                                         displayHdr.paperWhiteNits, error))
                        renderer.setOverFrame([&](VkCommandBuffer cmd) { movie.compose(cmd); });
                    answer = error.empty() ? "" : "error " + error;
                } else if (op == "film" && w.size() >= 12) {
                    // film <file or pipe> <frames> <fps> <preroll> <ex ey ez lx ly lz fov>, again for each point.
                    Film f;
                    f.count = std::atoi(w[2].c_str());
                    f.fps = std::clamp(float(std::atof(w[3].c_str())), 1.0f, 480.0f);
                    f.frame = -std::clamp(std::atoi(w[4].c_str()), 0, 2000);
                    for (size_t i = 5; i + 7 <= w.size(); i += 7) {
                        auto& p = f.points.emplace_back();
                        for (size_t c = 0; c < 7; ++c) p[c] = float(std::atof(w[i + c].c_str()));
                        p[6] = std::clamp(p[6], 5.0f, 170.0f);
                    }
                    if (f.count < 1 || (f.file = std::fopen(w[1].c_str(), "wb")) == nullptr) {
                        answer = "error cannot write " + w[1];
                    } else {
                        if (cameraMode != CameraMode::Free) setCamera(CameraMode::Free);
                        renderer.resetHistory();
                        film = std::move(f);
                        answer.clear();
                    }
                } else if (op == "share" && w.size() >= 2) {
                    pathTracedShare = std::clamp(float(std::atof(w[1].c_str())), 0.0f, 100.0f); // (100 path traced, 0 classic)
                    wiping = false;
                } else if (op == "shot" && w.size() >= 2 && !mayWritePicture(w[1])) {
                    answer = "error the menu's channel saves pictures (.png) only into the temporary folder";
                } else if (op == "shot" && w.size() >= 2) {
                    pendingPath = w[1];
                    const double settle = w.size() >= 3 ? std::atof(w[2].c_str()) : 1.5;
                    pendingUntil = now + uint64_t(std::max(settle, 0.05) * 1e9);
                    pending = command;
                    answer.clear(); // (answered when saved)
                } else if (op == "pick" && w.size() >= 3) {
                    answer = "ok " + std::to_string(textureAt(float(std::atof(w[1].c_str())), float(std::atof(w[2].c_str()))));
                } else if (op == "point" && w.size() >= 3) {
                    // The scene's surface seen through a point of the picture: where (game units, for placed lights;
                    // and the scene's), its normal (scene).
                    float origin[3], dir[3];
                    flyCamera.ray(float(std::atof(w[1].c_str())) * 2.0f - 1.0f, 1.0f - float(std::atof(w[2].c_str())) * 2.0f, aspect,
                                  origin, dir);
                    Vec3 hit, normal;
                    if (!pickMeshPoint({origin[0], origin[1], origin[2]}, {dir[0], dir[1], dir[2]}, hit, normal)) answer = "error nothing there";
                    else {
                        const float scene[3] = {hit.x, hit.y, hit.z};
                        float game[3];
                        levellights::toGame(meshScene, scene, game);
                        char text[200];
                        std::snprintf(text, sizeof(text), "ok game %.2f %.2f %.2f | scene %.2f %.2f %.2f | normal %.2f %.2f %.2f",
                                      game[0], game[1], game[2], hit.x, hit.y, hit.z, normal.x, normal.y, normal.z);
                        answer = text;
                    }
                } else if (op == "rays") {
                    // rays <ox oy oz dx dy dz>...: how far the scene is along each (a unit direction), -1 nothing.
                    // (over the processor's cores: thousands are asked for at once)
                    std::vector<float> along((w.size() - 1) / 6, -1.0f);
                    const size_t threads = std::clamp<size_t>(std::thread::hardware_concurrency() / 2, 1, 16);
                    std::vector<std::thread> working;
                    for (size_t k = 0; k < threads; ++k)
                        working.emplace_back([&, k] {
                            for (size_t i = k; i < along.size(); i += threads) {
                                float f[6];
                                for (size_t c = 0; c < 6; ++c) f[c] = float(std::atof(w[1 + i * 6 + c].c_str()));
                                Vec3 hit, normal;
                                if (!pickMeshPoint({f[0], f[1], f[2]}, {f[3], f[4], f[5]}, hit, normal)) continue;
                                const Vec3 d{hit.x - f[0], hit.y - f[1], hit.z - f[2]};
                                along[i] = std::sqrt(dot(d, d));
                            }
                        });
                    for (std::thread& t : working) t.join();
                    answer = "ok";
                    for (float a : along) {
                        char text[24];
                        std::snprintf(text, sizeof(text), " %.2f", a);
                        answer += text;
                    }
                } else if (op == "lapline") {
                    // The race line (the game's spline): its places, evenly along the lap.
                    answer = "ok";
                    for (const auto& l : meshScene.raceLine)
                        for (float x : l) {
                            char text[24];
                            std::snprintf(text, sizeof(text), " %.3f", x);
                            answer += text;
                        }
                } else if (op == "grid") {
                    // The textures seen, over a grid of the picture: each with its share of the points (most first).
                    const int n = w.size() >= 2 ? std::clamp(std::atoi(w[1].c_str()), 2, 64) : 16;
                    std::map<int, int> seen;
                    for (int y = 0; y < n; ++y)
                        for (int x = 0; x < n; ++x) ++seen[textureAt((float(x) + 0.5f) / float(n), (float(y) + 0.5f) / float(n))];
                    std::vector<std::pair<int, int>> list(seen.begin(), seen.end());
                    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
                    answer = "ok";
                    for (const auto& [t, c] : list) {
                        const auto link = materialPresets.links.find(t);
                        answer += " " + std::to_string(t) + ":" + std::to_string(c * 100 / (n * n)) + "%" +
                                  (link != materialPresets.links.end() ? "[" + link->second + "]" : materialTable.count(t) ? "[own]" : "");
                    }
                } else if (op == "textures") {
                    // The track's textures, each with its triangles (most first) and what sets it.
                    std::map<int, uint32_t> count;
                    for (const MeshGroup& g : meshScene.groups) (void)g;
                    for (uint32_t t = 0; t < meshScene.triangleCount(); ++t) ++count[meshScene.materialTextures[meshScene.triangleMaterials[t]]];
                    std::vector<std::pair<int, uint32_t>> list(count.begin(), count.end());
                    std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
                    answer = "ok";
                    for (const auto& [t, c] : list) {
                        const auto link = materialPresets.links.find(t);
                        answer += " " + std::to_string(t) + ":" + std::to_string(c) +
                                  (link != materialPresets.links.end() ? "[" + link->second + "]" : materialTable.count(t) ? "[own]" : "");
                    }
                } else if (op == "texture" && w.size() >= 2) {
                    const int t = std::atoi(w[1].c_str());
                    if (w.size() >= 4 && w[2] == "set") {
                        MaterialParams p = textureParams(t);
                        if (!material::fromJson(rest(command, 3), p)) answer = "error the settings did not read (JSON)";
                        else {
                            materialPresets.links.erase(t); // (its own settings now)
                            materialPresets.own.erase(t);
                            applyTextures({{t, p}});
                        }
                    } else if (w.size() >= 4 && w[2] == "own") {
                        // texture <t> own <json>: linked, it keeps its preset; what the settings change is its own.
                        if (!materialPresets.links.count(t)) answer = "error not linked to a preset";
                        else {
                            MaterialParams p = textureParams(t);
                            std::set<std::string> present;
                            if (!material::fromJsonOnto(rest(command, 3), p, present)) answer = "error the settings did not read (JSON)";
                            else {
                                rememberUndo();
                                for (const std::string& f : present)
                                    if (!material::isSurfaceField(f)) materialPresets.own[t].insert(f);
                                applyTextures({{t, p}});
                                materialUnsaved = true;
                            }
                        }
                    } else if (w.size() >= 3 && w[2] == "reset") {
                        materialPresets.links.erase(t);
                        materialPresets.own.erase(t);
                        applyTextures({{t, MaterialParams{}}});
                    } else {
                        const auto link = materialPresets.links.find(t);
                        answer = "ok " + (link != materialPresets.links.end() ? "preset " + link->second + " " : std::string()) +
                                 oneLine(material::toJson(textureParams(t)));
                    }
                } else if (op == "presets") {
                    std::map<std::string, int> users;
                    for (const auto& [t, name] : materialPresets.links) ++users[name];
                    answer = "ok";
                    for (const auto& [name, p] : materialPresets.presets) answer += " " + name + ":" + std::to_string(users[name]);
                } else if (op == "preset" && w.size() >= 2) {
                    const std::string name = w[1];
                    if (w.size() >= 3 && w[2] == "set") {
                        const MaterialParams before = materialPresets.presets.count(name) ? materialPresets.presets[name] : MaterialParams{};
                        MaterialParams p = before;
                        if (!material::fromJson(rest(command, 3), p)) answer = "error the settings did not read (JSON)";
                        else {
                            rememberUndo();
                            materialPresets.presets[name] = p;
                            // (built on another: what changed is its own)
                            if (materialPresets.bases.count(name))
                                for (const std::string& f : material::changedFields(before, p))
                                    if (!material::isSurfaceField(f)) materialPresets.baseOwn[name].insert(f);
                            presetChanged(name);
                            materialUnsaved = true;
                        }
                    } else if (w.size() >= 4 && w[2] == "base") {
                        // preset <name> base <other> | none: built on another preset (its own settings none yet), or on none.
                        rememberUndo();
                        if (!material::setPresetBase(materialPresets, name, w[3] == "none" ? std::string() : w[3]))
                            answer = "error no such preset (or it builds on this one)";
                        else presetChanged(name), materialUnsaved = true;
                    } else if (w.size() >= 4 && w[2] == "rename") {
                        // preset <name> rename <new>: its textures and the presets built on it keep to it.
                        const std::string to = w[3];
                        if (!materialPresets.presets.count(name)) answer = "error no such preset";
                        else if (to.empty() || materialPresets.presets.count(to)) answer = "error a preset has that name";
                        else {
                            rememberUndo();
                            auto node = materialPresets.presets.extract(name);
                            node.key() = to;
                            materialPresets.presets.insert(std::move(node));
                            for (auto& entry : materialPresets.links)
                                if (entry.second == name) entry.second = to;
                            for (auto& entry : materialPresets.bases)
                                if (entry.second == name) entry.second = to;
                            if (auto b = materialPresets.bases.extract(name)) b.key() = to, materialPresets.bases.insert(std::move(b));
                            if (auto o = materialPresets.baseOwn.extract(name)) o.key() = to, materialPresets.baseOwn.insert(std::move(o));
                            materialUnsaved = true;
                        }
                    } else if (w.size() >= 3 && w[2] == "back") {
                        // preset <name> back: what it changes forgotten, all of it its base's again.
                        rememberUndo();
                        materialPresets.baseOwn.erase(name);
                        presetChanged(name);
                        materialUnsaved = true;
                    } else if (w.size() >= 3 && w[2] == "delete") {
                        std::set<int> linked;
                        for (const auto& [t, n] : materialPresets.links) if (n == name) linked.insert(t);
                        linkTextures(linked, "");
                        presetGone(name);
                        materialPresets.presets.erase(name);
                    } else if (!materialPresets.presets.count(name)) {
                        answer = "error no such preset";
                    } else {
                        std::string about;
                        if (const auto b = materialPresets.bases.find(name); b != materialPresets.bases.end()) {
                            about = "base \"" + b->second + "\" own";
                            if (const auto o = materialPresets.baseOwn.find(name); o != materialPresets.baseOwn.end())
                                for (const std::string& f : o->second) about += " " + f;
                            about += " | ";
                        }
                        answer = "ok " + about + oneLine(material::toJson(materialPresets.presets[name]));
                    }
                } else if (op == "link" && w.size() >= 3) {
                    if (!materialPresets.presets.count(w[1])) answer = "error no such preset";
                    else linkTextures(ints(rest(command, 2)), w[1]);
                } else if (op == "unlink" && w.size() >= 2) {
                    linkTextures(ints(rest(command, 1)), "");
                } else if (op == "look") {
                    if (w.size() >= 3) {
                        // A setting of the look now (key and its value or values, as the looks file writes them).
                        look.apply(swe1r::LookFile::Section{{w[1], rest(command, 2)}});
                        settingsChanged = true;
                    } else {
                        answer = "ok";
                        for (const auto& [k, v] : look.capture()) answer += " | " + k + " = " + v;
                    }
                } else if (op == "replay") {
                    // replay [<recorded frame>]: the recording held there (its state: the frame, loaded or not)
                    if (!replaying) answer = "error no recording is open (--swe1r-replay)";
                    else {
                        if (w.size() >= 2) replayPaused = true, replayStep = int(replay.indexOf(uint32_t(std::atoi(w[1].c_str())))) - int(replay.index());
                        answer = "ok " + std::to_string(replay.frame(replay.index()).index) + (replayReadyLast && !pendingLoad.valid() ? " ready" : " loading");
                    }
                } else if (op == "ui") {
                    // ui <tab> [<texture> [<x> <y> <width> <height> [<scale>]]]: EP1ReTraced's menu open there (its window: shares of the picture; how large); ui off
                    menuOpen = w.size() >= 2 && w[1] != "off";
                    if (menuOpen) startTab = w[1];
                    if (w.size() >= 3) selectedTexture = std::atoi(w[2].c_str());
                    menuPlace = {0.0f, 0.0f, 0.0f, 0.0f};
                    for (size_t i = 0; i < 4 && w.size() >= 7; ++i) menuPlace[i] = float(std::atof(w[3 + i].c_str()));
                    if (w.size() >= 8) ui.setScale(std::clamp(float(std::atof(w[7].c_str())), 0.5f, 4.0f));
                } else if (op == "lights") {
                    // The track's placed lights: list, or "lights set <the looks file's lightN lines, ';' between>".
                    if (w.size() >= 2 && w[1] == "set") {
                        swe1r::LookFile::Section s;
                        std::istringstream in(rest(command, 2));
                        int i = 0;
                        for (std::string one; std::getline(in, one, ';');)
                            if (one.find_first_not_of(' ') != std::string::npos) s["light" + std::to_string(++i)] = one;
                        levelLights = levellights::read(s);
                        settingsChanged = true;
                        answer = "ok " + std::to_string(levelLights.size()) + " lights";
                    } else {
                        swe1r::LookFile::Section s;
                        levellights::write(levelLights, s);
                        answer = "ok " + std::to_string(levelLights.size());
                        for (const auto& [k, v] : s) answer += " | " + v;
                    }
                } else if (op == "looksave" && w.size() >= 2) {
                    const int planet = planetOf(swe1rModel);
                    if (w[1] == "default") {
                        looks.setDefaults(look.capture());
                    } else if (w[1] == "planet" && planet >= 0) {
                        swe1r::LookFile::Section below = builtInLook;
                        for (const auto& [k, v] : looks.defaults()) below[k] = v;
                        looks.setPlanet(planet, differing(look.capture(), below), planetNames[planet & 7]);
                    } else if (w[1] == "track" && swe1rModel >= 0) {
                        const char* name = swe1r::trackName(swe1rModel);
                        swe1r::LookFile::Section mine = differing(look.capture(), lookBelowTrack(swe1rModel));
                        levellights::write(levelLights, mine);
                        looks.setTrack(swe1rModel, mine, name ? name : "");
                    } else {
                        answer = "error looksave default|planet|track (with a track loaded)";
                    }
                    if (answer == "ok" && !saveLooks()) answer = "error the looks were not saved";
                    else if (answer == "ok") lookApplied = captureLook();
                } else if (op == "save") {
                    if (!materialSaveBlocked.empty()) answer = "error " + materialSaveBlocked;
                    else if (!material::save(materialPath, materialTable, materialUses, materialPresets)) answer = "error could not save";
                    else materialUnsaved = false, answer = "ok " + materialPath;
                } else if (op == "flight") {
                    toggleFlight(); // (as L)
                    answer = (flight.file.is_open() ? "ok on " : "ok off ") + flight.path;
                } else if (op == "lamp") {
                    toggleLamp(), answer = lampWanted ? "ok on" : "ok off"; // (as F)
                } else if (op == "stats") {
                    answer = "ok open=" + std::to_string(renderer.openAround()) + " lamp=" + std::to_string(lampOn) + " podlights=" +
                             std::to_string(podHeadlights.size()) + " adaptation=" + std::to_string(adaptation);
                    char text[48];
                    for (int i = 0; i < Renderer::TimerCount; ++i) {
                        std::snprintf(text, sizeof(text), " %s=%.3f", Renderer::timerName(i), renderer.gpuTimings()[i]);
                        answer += text;
                    }
                } else if (op == "quit") {
                    running = false;
                } else {
                    answer = "error unknown: ping, load <model>, lapline, rays <ox oy oz dx dy dz>..., view <0-3|start>, lap <0-63>, pod <n>, camera [ex ey ez lx ly lz [fov]], filmreplay <file> <frames> <fps> <preroll> <seconds> <speed> <smooth>, film <file> <frames> <fps> <preroll> <ex ey ez lx ly lz fov>..., share <0-100>, "
                             "shot <png> [settle s], pick <x> <y>, point <x> <y>, grid [n], textures, texture <t> [set <json>|own <json>|reset], presets, "
                             "preset <name> [set <json>|delete], link <preset> <t,...>, unlink <t,...>, look [key value], "
                             "lights [set a;b], looksave default|planet|track, save, lamp, stats, quit";
                }
                if (!movieCommand.empty()) {
                    if (answer.rfind("error", 0) == 0) std::printf("Movie: %s: %s\n", movieCommand.c_str(), answer.c_str());
                    goto nextCommand; // (all of this frame's)
                }
                if (!answer.empty()) control.reply(answer);
            }
        }
        if (!smokeDir.empty()) {
            // The smoke test's batch: track, view, path traced then classic.
            static size_t track = 0;
            static int view = -1, phase = 0, frames = 0;
            static uint64_t phaseStart = 0, sumStart = 0;
            static double sum[Renderer::TimerCount] = {};
            static int summed = 0;
            static std::ofstream out;
            static std::vector<std::array<float, 6>> views;
            const uint64_t now = SDL_GetTicksNS();
            if (!out.is_open()) {
                std::filesystem::create_directories(utf8Path(smokeDir));
                out.open(utf8Path(smokeDir) / "smoke.txt", std::ios::app);
                if (smokeTracks.empty())
                    for (int m : {115, 128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 148,
                                  231, 232, 233, 315, 1})
                        smokeTracks.push_back(m);
            }
            auto line = [&](const char* kind) {
                // model view kind frameMs then each GPU pass's ms (Renderer::timerName order), the picture's name
                char text[512];
                int n = std::snprintf(text, sizeof(text), "%d %d %s %.3f", swe1rModel, view, kind,
                                      summed ? double(now - sumStart) * 1e-6 / double(summed) : 0.0);
                for (int i = 0; i < Renderer::TimerCount && n > 0 && n < int(sizeof(text)); ++i)
                    n += std::snprintf(text + n, sizeof(text) - size_t(n), " %s=%.3f", Renderer::timerName(i), summed ? sum[i] / summed : 0.0);
                out << text << "\n";
                out.flush();
            };
            auto shot = [&](const char* kind) {
                const std::string file = (utf8Path(smokeDir) /
                                          (std::to_string(swe1rModel) + "-" + std::to_string(view) + "-" + kind + ".png")).string();
                renderer.saveScreenshot(file.c_str());
            };
            auto beginView = [&] {
                const auto& v = views[size_t(view)];
                if (cameraMode != CameraMode::Free) setCamera(CameraMode::Free);
                flyCamera.lookAt(Vec3{v[0], v[1], v[2]}, Vec3{v[3], v[4], v[5]});
                pathTracedShare = 100.0f;
                wiping = false;
                renderer.resetHistory();
                phase = 0;
                phaseStart = now;
                summed = 0;
                frames = 0;
            };
            if (view < 0) {
                // The next track (the first frames: the one asked for on the command line, if any, is replaced).
                if (track >= smokeTracks.size()) {
                    running = false;
                } else {
                    const int model = smokeTracks[track++];
                    if (!loadSwe1r(model) || meshScene.lapViews.empty()) {
                        out << model << " -1 failed" << (swe1rModel == model ? " (no views)" : " (did not load)") << "\n";
                        out.flush();
                    } else {
                        views = meshScene.lapViews;
                        view = 0;
                        beginView();
                    }
                }
            } else {
                ++frames;
                const double t = double(now - phaseStart) * 1e-9;
                // (summed: path traced from 0.5 s, its last second; the classic picture its last frames)
                const bool summing = phase == 0 ? t >= 0.5 : frames > 4;
                if (summing) {
                    if (!summed) sumStart = now, std::fill(std::begin(sum), std::end(sum), 0.0);
                    else for (int i = 0; i < Renderer::TimerCount; ++i) sum[i] += renderer.gpuTimings()[i];
                    ++summed;
                }
                if (phase == 0 && t >= 1.5) {
                    shot("pathtraced");
                    --summed; // (the first summed frame only started the clock)
                    line("pathtraced");
                    phase = 1;
                    frames = 0;
                    summed = 0;
                    pathTracedShare = 0.0f; // the classic picture
                } else if (phase == 1 && frames >= 12) {
                    shot("classic");
                    --summed;
                    line("classic");
                    if (++view >= int(views.size())) view = -1;
                    else beginView();
                }
            }
        }
        ++totalFrames;
        if (totalFrames > 120) { // (the GPU timings averaged over the run, past its first two seconds or so)
            for (int i = 0; i < Renderer::TimerCount; ++i) gpuMsSum[i] += renderer.gpuTimings()[i];
            ++gpuMsFrames;
        }
        if (film.file) {
            static std::vector<uint16_t> halves;
            static std::vector<uint32_t> pixels, levels; // (levels: each 16-bit float as the output's whole number)
            static bool levelsHdr = false;
            bool ok = true;
            if (film.frame >= 0) {
                if (levels.empty() || levelsHdr != gpu.hdrActive) {
                    levelsHdr = gpu.hdrActive;
                    levels.resize(65536);
                    for (uint32_t h = 0; h < 65536; ++h) {
                        const int e = int(h >> 10 & 31), m = int(h & 1023);
                        const float v = h & 0x8000 || (e == 31 && m) ? 0.0f : e == 31 ? 1.0f : e ? std::ldexp(1.0f + float(m) / 1024.0f, e - 15) : std::ldexp(float(m), -24);
                        levels[h] = uint32_t(std::min(v, 1.0f) * (levelsHdr ? 1023.0f : 255.0f) + 0.5f);
                    }
                }
                renderer.readHalves(renderer.hudlessImage(), halves);
                pixels.resize(halves.size() / 4);
                const int bits = levelsHdr ? 10 : 8;
                const uint32_t opaque = levelsHdr ? 3u << 30 : 255u << 24;
                for (size_t i = 0; i < pixels.size(); ++i)
                    pixels[i] = levels[halves[i * 4]] | levels[halves[i * 4 + 1]] << bits | levels[halves[i * 4 + 2]] << 2 * bits | opaque;
                ok = std::fwrite(pixels.data(), 4, pixels.size(), film.file) == pixels.size();
            }
            // (a recording's: not before its track is there)
            const bool ready = !film.replayed || film.frame >= 0 || (replayReadyLast && !pendingLoad.valid() && photo && cameraMode == CameraMode::Free);
            if (ready) ++film.frame;
            if (film.frame >= film.count || !ok) {
                std::fclose(film.file);
                film.file = nullptr;
                control.reply(ok ? "ok " + std::to_string(film.count) + " frames " + std::to_string(renderer.hudlessImage().extent.width) + "x" +
                                       std::to_string(renderer.hudlessImage().extent.height) + (gpu.hdrActive ? " HDR10" : " SDR")
                                 : "error cut short at frame " + std::to_string(film.frame - 1));
            }
        }
        if (!replayShotPath.empty()) {
            if (renderer.saveScreenshot(replayShotPath.c_str(), pictureTexts())) std::printf("Replay: saved %s\n", replayShotPath.c_str());
            replayShotPath.clear();
            if (replayShotNext >= replayShots.size()) running = false; // the last one
        }
        if (tagShot) {
            // A tagged view: a line to open it again (the track, the pod, the camera; the recording's
            // frame) and its picture, in tags\ next to the exe.
            tagShot = false;
            const char* base = SDL_GetBasePath();
            const std::filesystem::path dir = std::filesystem::path(base ? base : ".") / "tags";
            std::error_code ignored;
            std::filesystem::create_directories(dir, ignored);
            char name[64];
            const std::time_t now = std::time(nullptr);
            std::tm local{};
            localtime_s(&local, &now);
            std::strftime(name, sizeof(name), "tag_%Y%m%d_%H%M%S", &local);
            const Vec3 e = flyCamera.eye, l = flyCamera.eye + flyCamera.forward();
            char line[512];
            std::snprintf(line, sizeof(line), "%s: --swe1r %d --swe1r-pod %d --eye %.3f %.3f %.3f --look %.3f %.3f %.3f --time %.2f%s%s",
                          name, swe1rModel, swe1rPod, e.x, e.y, e.z, l.x, l.y, l.z, timeOfDay,
                          cameraMode == CameraMode::Game ? "  (the game's camera)" : "",
                          replaying ? ("  replay frame " + std::to_string(replay.frame(replay.index()).index)).c_str() : "");
            std::ofstream((dir / "tags.txt"), std::ios::app) << line << "\n";
            const std::string picture = (dir / (std::string(name) + ".png")).string();
            renderer.saveScreenshot(picture.c_str(), pictureTexts());
            std::printf("Tagged: %s\n", line);
        }
        if (photoShot) {
            // Ctrl+I: EP1ReTraced's picture at its full quality, into the user's Pictures.
            photoShot = false;
            const char* pictures = SDL_GetUserFolder(SDL_FOLDER_PICTURES);
            std::filesystem::path dir = std::filesystem::path(pictures ? pictures : ".") / "EP1ReTraced";
            std::error_code ignored;
            std::filesystem::create_directories(dir, ignored);
            char name[64];
            const std::time_t now = std::time(nullptr);
            std::tm local{};
            localtime_s(&local, &now);
            std::strftime(name, sizeof(name), "EP1ReTraced_%Y%m%d_%H%M%S", &local);
            std::filesystem::path file = dir / (std::string(name) + ".png");
            for (int n = 2; std::filesystem::exists(file) && n < 1000; ++n) file = dir / (std::string(name) + "_" + std::to_string(n) + ".png");
            const std::string path = file.string();
            if (renderer.saveScreenshot(path.c_str(), pictureTexts())) std::printf("SWE1R: photo saved %s\n", path.c_str());
        }

        // This frame's CPU time: its work, without the waits for the GPU and the display.
        cpuMs += (std::max(float(double(SDL_GetTicksNS() - workStart) * 1e-6) - renderer.lastWaitMs(), 0.0f) - cpuMs) * 0.05f;
        ++framesSinceTitle;
        titleTimer += dt;
        if (titleTimer > 0.5f) {
            char title[512];
            const float* gpuMs = renderer.gpuTimings();
            float frameMs = 1000.0f * titleTimer / float(framesSinceTitle);
            float displayedFps = 1000.0f / frameMs * float(streamline.presentedFramesPerRender());
            VkExtent2D render = renderer.renderExtent();
            std::snprintf(title, sizeof(title),
                          "EP1ReTraced  |  %s  |  %.0f fps (%.2f ms, GPU %.2f)  |  DLSS %s %ux%u -> %dx%d  |  FG %s  |  %s  |  %u bounces  |  exposure %.2f  |  camera: %s [P]  |  %s  |  menu [M, Alt held]",
                          swe1rModel >= 0 && swe1r::trackName(swe1rModel) ? swe1r::trackName(swe1rModel) : "no track",
                          displayedFps, frameMs, gpuMs[Renderer::TimerTotal],
                          renderer.upscaleMode() == Streamline::UpscaleMode::Off ? "off"
                                                                                 : Streamline::upscaleModeName(renderer.upscaleMode()),
                          render.width, render.height, width, height, streamline.frameGenEnabled() ? "on" : "off",
                          renderer.rayReconstruction() ? "DLSS-RR" : (denoise ? "SVGF" : "raw"), maxBounces, exposure,
                          cameraModeNames[int(cameraMode)],
                          gpu.hdrActive ? "HDR10" : "SDR");
            SDL_SetWindowTitle(window, title);
            titleTimer = 0.0f;
            framesSinceTitle = 0;
        }
    }

    double seconds = double(SDL_GetTicksNS() - startTicks) * 1e-9;
    std::printf("Average frame: %.2f ms over %llu frames at %dx%d\n",
                1000.0 * seconds / double(std::max<uint64_t>(totalFrames, 1)), (unsigned long long)totalFrames, width, height);
    std::printf("GPU ms:");
    for (int i = 0; i < Renderer::TimerCount; ++i) std::printf("  %s %.2f", Renderer::timerName(i), renderer.gpuTimings()[i]);
    std::printf("\n");
    if (gpuMsFrames) {
        std::printf("GPU ms, average of %llu frames:", (unsigned long long)gpuMsFrames);
        for (int i = 0; i < Renderer::TimerCount; ++i) std::printf("  %s %.3f", Renderer::timerName(i), gpuMsSum[i] / double(gpuMsFrames));
        std::printf("\n");
    }
    if (stabilityFrames > 1) {
        // Same constants every frame (camera and clock frozen): any change in the
        // output is noise or jitter the upscaler failed to cancel. Mean |delta| in 8-bit units.
        std::vector<float> before, after;
        renderer.readOutput(before);
        double total = 0.0;
        for (int i = 0; i < stabilityFrames; ++i) {
            streamline.beginFrame();
            previous.frame[0] = 0;
            renderer.drawFrame(previous);
            renderer.readOutput(after);
            double sum = 0.0;
            for (size_t p = 0; p < after.size(); p += 4) {
                for (int ch = 0; ch < 3; ++ch) sum += std::fabs(double(after[p + ch]) - double(before[p + ch]));
            }
            total += sum / double(after.size() / 4 * 3) * 255.0;
            before.swap(after);
        }
        std::printf("Stability: mean frame-to-frame change %.3f (8-bit units) over %d frames\n", total / stabilityFrames,
                    stabilityFrames);
    }
    if (screenshotPath && renderer.saveScreenshot(screenshotPath)) std::printf("Saved %s\n", screenshotPath);
    // Each step of the exit in the log (as it goes: one that never ends is the last there).
    auto exitStep = [](const char* what) {
        std::printf("EP1ReTraced exit: %s\n", what);
        std::fflush(stdout);
    };
    // (a recording going on: finished and saved first, before anything at exit that could fail)
    exitStep("the controller");
    padLink.shutdown(const_cast<Swe1rPicture*>(pictureLink.block())); // (before SDL: its haptics' stream)
    exitStep("the recordings");
    recorder.shutdown();
    recorderOriginal.shutdown();
    clientSettings.flush(); // (a change not yet written)
    // Nothing left to keep: if the rest (the GPU's, Streamline's) hangs, the process ends anyway after 10 s
    // rather than stay behind the game, holding the GPU.
    armExitWatchdog(10);
    exitStep("Streamline's last frames");
    if (pictureOut) {
        // Inside the game (no presents): a few frames presented empty, for Streamline to free what it
        // still holds before it goes (see Renderer::presentEmptyFrames).
        renderer.presentEmptyFrames(Renderer::EmptyPresentsToFree);
        for (uint32_t i = 0; i < Renderer::EmptyPresentsToFree; ++i) {
            streamline.beginFrame(false);
            renderer.drawFrame(previous);
        }
    }
    // (only the Save button writes the texture settings: edits not saved are left out)
    if (materialUnsaved) std::printf("SWE1R: texture settings changed and not saved (%s left as it was)\n", materialPath.c_str());
    exitStep("the GPU idle");
    vkDeviceWaitIdle(gpu.device);
    exitStep("the picture link, the menu, the renderer");
    pictureLink.shutdown();
    ui.shutdown();
    renderer.shutdown();
    exitStep("Streamline");
    streamline.shutdown(); // before the Vulkan device and instance go away
    exitStep("Vulkan");
    gpu.shutdown();
    exitStep("SDL");
    SDL_DestroyWindow(window);
    SDL_Quit();
    exitStep("done");
    return 0;
}
