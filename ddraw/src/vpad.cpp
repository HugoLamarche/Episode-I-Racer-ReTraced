#include "vpad.h"

#include "common.h"
#include "display.h"
#include "game.h"

#define DIRECTINPUT_VERSION 0x0700
#include <dinput.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace vpad {

void install(IDirectInputA* ours);

namespace {

// Its identity among the game's devices (any GUIDs of our own; a force feedback driver's set: it has one).
const GUID InstanceGuid = {0xb0808333, 0x14d3, 0x4a7d, {0x94, 0xa6, 0xfc, 0xd6, 0x7f, 0xa9, 0xf7, 0x01}};
const GUID ProductGuid = {0xb0808333, 0x14d3, 0x4a7d, {0x94, 0xa6, 0xfc, 0xd6, 0x7f, 0xa9, 0xf7, 0x02}};
const GUID FFDriverGuid = {0xb0808333, 0x14d3, 0x4a7d, {0x94, 0xa6, 0xfc, 0xd6, 0x7f, 0xa9, 0xf7, 0x03}};
const char* const Name = "EP1ReTraced Gamepad";

Swe1rPicture* g_block = nullptr;
bool g_held = false;
bool g_hideReal = true;
CRITICAL_SECTION g_lock;

double now() {
    static LARGE_INTEGER frequency{};
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / double(frequency.QuadPart);
}

// Its axes, in the joystick format's order (X, Y, Z, Rx, Ry, Rz: DIJOYSTATE's first six LONGs).
const GUID* const AxisGuids[6] = {&GUID_XAxis, &GUID_YAxis, &GUID_ZAxis, &GUID_RxAxis, &GUID_RyAxis, &GUID_RzAxis};
const char* const AxisNames[6] = {"Turn", "Pitch", "Throttle", "Roll", "Unused", "Brake"};
constexpr int Buttons = 10; // (the game's actions: SWE1R_ACTION_THRUST .. ROLL_RIGHT)
const char* const ButtonNames[Buttons] = {"Thrust", "Brake", "Boost", "Repair", "Slide", "Special", "Camera", "Look back",
                                          "Roll left", "Roll right"};

// ---------------------------------------------------------------- effects

enum class Kind { Constant, Ramp, Periodic, Condition, Custom, Unknown };

Kind kindOf(REFGUID g) {
    if (g == GUID_ConstantForce) return Kind::Constant;
    if (g == GUID_RampForce) return Kind::Ramp;
    if (g == GUID_Square || g == GUID_Sine || g == GUID_Triangle || g == GUID_SawtoothUp || g == GUID_SawtoothDown) return Kind::Periodic;
    if (g == GUID_Spring || g == GUID_Damper || g == GUID_Inertia || g == GUID_Friction) return Kind::Condition;
    if (g == GUID_CustomForce) return Kind::Custom;
    return Kind::Unknown;
}

const char* nameOf(REFGUID g) {
    if (g == GUID_ConstantForce) return "constant";
    if (g == GUID_RampForce) return "ramp";
    if (g == GUID_Square) return "square";
    if (g == GUID_Sine) return "sine";
    if (g == GUID_Triangle) return "triangle";
    if (g == GUID_SawtoothUp) return "saw up";
    if (g == GUID_SawtoothDown) return "saw down";
    if (g == GUID_Spring) return "spring";
    if (g == GUID_Damper) return "damper";
    if (g == GUID_Inertia) return "inertia";
    if (g == GUID_Friction) return "friction";
    if (g == GUID_CustomForce) return "custom";
    return "unknown";
}

class Effect;
class Pad;
int categoryOf(Kind kind, DWORD duration, const std::vector<BYTE>& params, const char*& name);
std::vector<Effect*> g_effects; // every effect alive (any pad's), under g_lock
float g_gain = 1.0f;           // the device's (DIPROP_FFGAIN)
bool g_actuators = true, g_paused = false;
int g_logged = 0;

class Effect : public IDirectInputEffect {
public:
    int category = SWE1R_FFB_OTHER; // (its name and category in the game's effect files: categoryOf)
    const char* name = "?";
    explicit Effect(REFGUID guid) : guid_(guid), kind_(kindOf(guid)) {
        EnterCriticalSection(&g_lock);
        g_effects.push_back(this);
        LeaveCriticalSection(&g_lock);
    }
    ~Effect() {
        EnterCriticalSection(&g_lock);
        g_effects.erase(std::remove(g_effects.begin(), g_effects.end(), this), g_effects.end());
        LeaveCriticalSection(&g_lock);
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, LPVOID* out) override {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IDirectInputEffect) {
            *out = this;
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&refs_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = InterlockedDecrement(&refs_);
        if (n == 0) delete this;
        return ULONG(n);
    }
    // IDirectInputEffect
    HRESULT STDMETHODCALLTYPE Initialize(HINSTANCE, DWORD, REFGUID) override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE GetEffectGuid(LPGUID g) override {
        if (!g) return E_POINTER;
        *g = guid_;
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE GetParameters(LPDIEFFECT e, DWORD flags) override {
        if (!e) return E_POINTER;
        EnterCriticalSection(&g_lock);
        HRESULT hr = DI_OK;
        if (flags & DIEP_DURATION) e->dwDuration = duration_;
        if (flags & DIEP_SAMPLEPERIOD) e->dwSamplePeriod = samplePeriod_;
        if (flags & DIEP_GAIN) e->dwGain = gain_;
        if (flags & DIEP_TRIGGERBUTTON) e->dwTriggerButton = triggerButton_;
        if (flags & DIEP_TRIGGERREPEATINTERVAL) e->dwTriggerRepeatInterval = triggerRepeat_;
        if (flags & (DIEP_AXES | DIEP_DIRECTION)) {
            if (e->cAxes < axes_.size()) {
                e->cAxes = DWORD(axes_.size());
                hr = DIERR_MOREDATA;
            } else {
                e->cAxes = DWORD(axes_.size());
                if ((flags & DIEP_AXES) && e->rgdwAxes) std::copy(axes_.begin(), axes_.end(), e->rgdwAxes);
                if ((flags & DIEP_DIRECTION) && e->rglDirection) {
                    std::copy(direction_.begin(), direction_.end(), e->rglDirection);
                    e->dwFlags = (e->dwFlags & ~(DIEFF_CARTESIAN | DIEFF_POLAR | DIEFF_SPHERICAL)) | coordinates_;
                }
            }
        }
        if ((flags & DIEP_ENVELOPE) && e->lpEnvelope) {
            if (hasEnvelope_) *e->lpEnvelope = envelope_;
            else e->lpEnvelope = nullptr;
        }
        if (flags & DIEP_TYPESPECIFICPARAMS) {
            if (e->cbTypeSpecificParams < params_.size()) {
                e->cbTypeSpecificParams = DWORD(params_.size());
                hr = DIERR_MOREDATA;
            } else {
                e->cbTypeSpecificParams = DWORD(params_.size());
                if (e->lpvTypeSpecificParams && !params_.empty()) std::memcpy(e->lpvTypeSpecificParams, params_.data(), params_.size());
            }
        }
        if ((flags & DIEP_STARTDELAY) && e->dwSize >= sizeof(DIEFFECT)) e->dwStartDelay = startDelay_;
        LeaveCriticalSection(&g_lock);
        return hr;
    }
    HRESULT STDMETHODCALLTYPE SetParameters(LPCDIEFFECT e, DWORD flags) override {
        if (!e) return E_POINTER;
        EnterCriticalSection(&g_lock);
        if (flags & DIEP_DURATION) duration_ = e->dwDuration;
        if (flags & DIEP_SAMPLEPERIOD) samplePeriod_ = e->dwSamplePeriod;
        if (flags & DIEP_GAIN) gain_ = e->dwGain;
        if (flags & DIEP_TRIGGERBUTTON) triggerButton_ = e->dwTriggerButton;
        if (flags & DIEP_TRIGGERREPEATINTERVAL) triggerRepeat_ = e->dwTriggerRepeatInterval;
        if ((flags & DIEP_AXES) && e->rgdwAxes) axes_.assign(e->rgdwAxes, e->rgdwAxes + std::min<DWORD>(e->cAxes, 8));
        if ((flags & DIEP_DIRECTION) && e->rglDirection) {
            direction_.assign(e->rglDirection, e->rglDirection + std::min<DWORD>(e->cAxes, 8));
            coordinates_ = e->dwFlags & (DIEFF_CARTESIAN | DIEFF_POLAR | DIEFF_SPHERICAL);
        }
        if (flags & DIEP_ENVELOPE) {
            hasEnvelope_ = e->lpEnvelope != nullptr;
            if (hasEnvelope_) envelope_ = *e->lpEnvelope;
        }
        if ((flags & DIEP_TYPESPECIFICPARAMS) && e->lpvTypeSpecificParams && e->cbTypeSpecificParams && e->cbTypeSpecificParams < 65536) {
            const BYTE* p = static_cast<const BYTE*>(e->lpvTypeSpecificParams);
            params_.assign(p, p + e->cbTypeSpecificParams);
            // A custom force's samples point elsewhere: kept here.
            if (kind_ == Kind::Custom && params_.size() >= sizeof(DICUSTOMFORCE)) {
                const DICUSTOMFORCE* c = reinterpret_cast<const DICUSTOMFORCE*>(p);
                customSamples_.clear();
                if (c->rglForceData && c->cSamples && c->cSamples < 100000)
                    customSamples_.assign(c->rglForceData, c->rglForceData + c->cSamples);
                customChannels_ = std::max<DWORD>(c->cChannels, 1);
                customPeriod_ = c->dwSamplePeriod;
            }
        }
        if ((flags & DIEP_STARTDELAY) && e->dwSize >= sizeof(DIEFFECT)) startDelay_ = e->dwStartDelay;
        LeaveCriticalSection(&g_lock);
        if (flags & DIEP_START) return Start(1, 0);
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE Start(DWORD iterations, DWORD flags) override {
        EnterCriticalSection(&g_lock);
        if (flags & DIES_SOLO)
            for (Effect* other : g_effects) other->playing_ = false;
        playing_ = true;
        iterations_ = iterations;
        started_ = now();
        LeaveCriticalSection(&g_lock);
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE Stop() override {
        EnterCriticalSection(&g_lock);
        playing_ = false;
        LeaveCriticalSection(&g_lock);
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE GetEffectStatus(LPDWORD status) override {
        if (!status) return E_POINTER;
        EnterCriticalSection(&g_lock);
        *status = playing_ && !finished(now()) ? DIEGES_PLAYING : 0;
        LeaveCriticalSection(&g_lock);
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE Download() override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE Unload() override {
        Stop();
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE Escape(LPDIEFFESCAPE) override { return DIERR_UNSUPPORTED; }

    // What it gives now (under g_lock): its value (-1..1, the gain in) and direction's x (-1..1), its
    // period (seconds; 0 for a steady one), how long it has been playing; a condition's strength apart.
    struct Now {
        float value = 0.0f, x = 0.0f, period = 0.0f, age = 0.0f, condition = 0.0f;
        float amplitude = 0.0f; // a periodic one's level (its envelope's, 0..1, the gain in)
        bool on = false;
    };
    Now at(double t) {
        Now n;
        if (!playing_) return n;
        double local = t - started_ - double(startDelay_) * 1e-6;
        if (local < 0.0) return n;
        if (finished(t)) {
            playing_ = false;
            return n;
        }
        n.age = float(local);
        const double length = duration_ == INFINITE ? 0.0 : double(duration_) * 1e-6;
        if (length > 0.0) local = std::fmod(local, length);
        const float gain = float(gain_) / 10000.0f;
        // Its envelope over a magnitude (0..10000).
        auto envelope = [&](float magnitude) {
            if (!hasEnvelope_) return magnitude;
            const double attack = double(envelope_.dwAttackTime) * 1e-6, fade = double(envelope_.dwFadeTime) * 1e-6;
            if (attack > 0.0 && local < attack) {
                const float f = float(local / attack);
                return float(envelope_.dwAttackLevel) + (magnitude - float(envelope_.dwAttackLevel)) * f;
            }
            if (length > 0.0 && fade > 0.0 && local > length - fade) {
                const float f = float((local - (length - fade)) / fade);
                return magnitude + (float(envelope_.dwFadeLevel) - magnitude) * std::clamp(f, 0.0f, 1.0f);
            }
            return magnitude;
        };
        float v = 0.0f;
        switch (kind_) {
        case Kind::Constant:
            if (params_.size() >= sizeof(DICONSTANTFORCE)) {
                const LONG m = reinterpret_cast<const DICONSTANTFORCE*>(params_.data())->lMagnitude;
                v = (m < 0 ? -1.0f : 1.0f) * envelope(float(std::labs(m)));
            }
            break;
        case Kind::Ramp:
            if (params_.size() >= sizeof(DIRAMPFORCE)) {
                const DIRAMPFORCE* r = reinterpret_cast<const DIRAMPFORCE*>(params_.data());
                const float f = length > 0.0 ? float(local / length) : 0.0f;
                const float m = float(r->lStart) + float(r->lEnd - r->lStart) * f;
                v = (m < 0 ? -1.0f : 1.0f) * envelope(std::fabs(m));
            }
            break;
        case Kind::Periodic:
            if (params_.size() >= sizeof(DIPERIODIC)) {
                const DIPERIODIC* p = reinterpret_cast<const DIPERIODIC*>(params_.data());
                const double period = std::max(double(p->dwPeriod) * 1e-6, 1e-3);
                n.period = float(period);
                double phase = double(p->dwPhase) / 36000.0 + local / period;
                phase -= std::floor(phase);
                float w = 0.0f;
                if (guid_ == GUID_Square) w = phase < 0.5 ? 1.0f : -1.0f;
                else if (guid_ == GUID_Sine) w = float(std::sin(phase * 6.283185307179586));
                else if (guid_ == GUID_Triangle) w = float(phase < 0.5 ? 4.0 * phase - 1.0 : 3.0 - 4.0 * phase);
                else if (guid_ == GUID_SawtoothUp) w = float(2.0 * phase - 1.0);
                else w = float(1.0 - 2.0 * phase);
                const float m = envelope(float(p->dwMagnitude));
                v = float(p->lOffset) + m * w;
                n.amplitude = std::clamp(m / 10000.0f, 0.0f, 1.0f) * gain;
            }
            break;
        case Kind::Custom:
            if (!customSamples_.empty()) {
                const double period = std::max(double(customPeriod_ ? customPeriod_ : samplePeriod_) * 1e-6, 1e-3);
                const size_t frames = customSamples_.size() / customChannels_;
                const size_t i = frames ? size_t(local / period) % frames : 0;
                v = envelope(float(customSamples_[i * customChannels_]));
            }
            break;
        case Kind::Condition:
            if (params_.size() >= sizeof(DICONDITION)) {
                const DICONDITION* c = reinterpret_cast<const DICONDITION*>(params_.data());
                const float coefficient = float(std::max(std::labs(c->lPositiveCoefficient), std::labs(c->lNegativeCoefficient))) / 10000.0f;
                const float saturation = float(std::max(c->dwPositiveSaturation, c->dwNegativeSaturation)) / 10000.0f;
                n.condition = std::clamp(coefficient * (saturation > 0.0f ? saturation : 1.0f), 0.0f, 1.0f) * gain;
            }
            break;
        default:
            break;
        }
        n.value = std::clamp(v / 10000.0f, -1.0f, 1.0f) * gain;
        // Its direction's sideways part (one axis: along it; polar: hundredths of a degree from north).
        n.x = 1.0f;
        if (direction_.size() >= 2) {
            if (coordinates_ == DIEFF_CARTESIAN) {
                const float x = float(direction_[0]), y = float(direction_[1]), l = std::sqrt(x * x + y * y);
                n.x = l > 0.0f ? x / l : 0.0f;
            } else {
                n.x = float(std::sin(double(direction_[0]) / 100.0 * 3.141592653589793 / 180.0));
            }
        } else if (axes_.size() == 1 && (axes_[0] == DIJOFS_Y || axes_[0] == 4u)) {
            n.x = 0.0f; // (along Y only)
        }
        n.on = true;
        return n;
    }
    Kind kind() const { return kind_; }
    // Its name and category, from the game's effect files (what it was created as).
    void recognise() { category = categoryOf(kind_, duration_, params_, name); }
    bool spring() const { return guid_ == GUID_Spring; }

    void describe(const char* what) const {
        if (g_logged >= 300) return;
        ++g_logged;
        std::string params;
        char buffer[160];
        if (kind_ == Kind::Constant && params_.size() >= sizeof(DICONSTANTFORCE))
            std::snprintf(buffer, sizeof(buffer), "magnitude %ld", reinterpret_cast<const DICONSTANTFORCE*>(params_.data())->lMagnitude), params = buffer;
        else if (kind_ == Kind::Periodic && params_.size() >= sizeof(DIPERIODIC)) {
            const DIPERIODIC* p = reinterpret_cast<const DIPERIODIC*>(params_.data());
            std::snprintf(buffer, sizeof(buffer), "magnitude %lu offset %ld period %lu us", p->dwMagnitude, p->lOffset, p->dwPeriod);
            params = buffer;
        } else if (kind_ == Kind::Condition && params_.size() >= sizeof(DICONDITION)) {
            const DICONDITION* c = reinterpret_cast<const DICONDITION*>(params_.data());
            std::snprintf(buffer, sizeof(buffer), "coefficients %ld/%ld saturation %lu/%lu", c->lPositiveCoefficient, c->lNegativeCoefficient,
                          c->dwPositiveSaturation, c->dwNegativeSaturation);
            params = buffer;
        } else if (kind_ == Kind::Ramp && params_.size() >= sizeof(DIRAMPFORCE)) {
            const DIRAMPFORCE* r = reinterpret_cast<const DIRAMPFORCE*>(params_.data());
            std::snprintf(buffer, sizeof(buffer), "from %ld to %ld", r->lStart, r->lEnd);
            params = buffer;
        }
        logf("vpad: %s %s effect \"%s\": duration %ld ms, gain %lu, %zu axes, direction %ld, %s%s\n", what, nameOf(guid_), name,
             duration_ == INFINITE ? -1L : long(duration_ / 1000), gain_, axes_.size(), direction_.empty() ? 0L : direction_[0],
             params.c_str(), hasEnvelope_ ? ", enveloped" : "");
    }

private:
    bool finished(double t) const {
        if (!playing_ || duration_ == INFINITE || iterations_ == INFINITE) return false;
        return t - started_ - double(startDelay_) * 1e-6 >= double(duration_) * 1e-6 * double(std::max<DWORD>(iterations_, 1));
    }

    LONG refs_ = 1;
    GUID guid_;
    Kind kind_;
    DWORD duration_ = INFINITE, samplePeriod_ = 0, gain_ = 10000, triggerButton_ = DIEB_NOTRIGGER, triggerRepeat_ = 0, startDelay_ = 0;
    std::vector<DWORD> axes_;
    std::vector<LONG> direction_;
    DWORD coordinates_ = DIEFF_CARTESIAN;
    bool hasEnvelope_ = false;
    DIENVELOPE envelope_{};
    std::vector<BYTE> params_;
    std::vector<LONG> customSamples_;
    DWORD customChannels_ = 1, customPeriod_ = 0;
    bool playing_ = false;
    DWORD iterations_ = 1;
    double started_ = 0.0;
};

// ---------------------------------------------------------------- the device

class Pad : public IDirectInputDevice7A {
public:
    Pad() {
        for (int a = 0; a < 6; ++a) range_[a][0] = 0, range_[a][1] = 65535;
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, LPVOID* out) override {
        if (!out) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IDirectInputDeviceA || iid == IID_IDirectInputDevice2A || iid == IID_IDirectInputDevice7A) {
            *out = this;
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&refs_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = InterlockedDecrement(&refs_);
        if (n == 0) delete this;
        return ULONG(n);
    }

    // IDirectInputDeviceA
    HRESULT STDMETHODCALLTYPE GetCapabilities(LPDIDEVCAPS caps) override {
        if (!caps || caps->dwSize < 0x18) return E_POINTER;
        const DWORD size = caps->dwSize;
        std::memset(caps, 0, size);
        caps->dwSize = size;
        caps->dwFlags = DIDC_ATTACHED | DIDC_FORCEFEEDBACK | DIDC_FFATTACK | DIDC_FFFADE | DIDC_SATURATION | DIDC_POSNEGCOEFFICIENTS |
                        DIDC_POSNEGSATURATION | DIDC_DEADBAND | DIDC_STARTDELAY;
        caps->dwDevType = devType();
        caps->dwAxes = 6;
        caps->dwButtons = Buttons;
        caps->dwPOVs = 1;
        if (size >= sizeof(DIDEVCAPS)) {
            caps->dwFFSamplePeriod = 10000;
            caps->dwFFMinTimeResolution = 1000;
            caps->dwFirmwareRevision = 1;
            caps->dwHardwareRevision = 1;
            caps->dwFFDriverVersion = 1;
        }
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumObjects(LPDIENUMDEVICEOBJECTSCALLBACKA callback, LPVOID ref, DWORD flags) override {
        if (!callback) return E_POINTER;
        const DWORD kinds = DIDFT_GETTYPE(flags);
        for (DWORD i = 0; i < 6 + 1 + Buttons; ++i) {
            DIDEVICEOBJECTINSTANCEA o;
            object(i, o);
            if (kinds && !(DIDFT_GETTYPE(o.dwType) & kinds)) continue;
            if ((flags & DIDFT_FFACTUATOR) && !(o.dwType & DIDFT_FFACTUATOR)) continue;
            if (callback(&o, ref) == DIENUM_STOP) break;
        }
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE GetProperty(REFGUID which, LPDIPROPHEADER header) override {
        if (!header) return E_POINTER;
        const size_t id = reinterpret_cast<size_t>(&which);
        if (id == size_t(&DIPROP_RANGE) && header->dwSize >= sizeof(DIPROPRANGE)) {
            const int a = axisOf(header);
            if (a < 0) return DIERR_OBJECTNOTFOUND;
            DIPROPRANGE* r = reinterpret_cast<DIPROPRANGE*>(header);
            r->lMin = range_[a][0];
            r->lMax = range_[a][1];
            return DI_OK;
        }
        if (header->dwSize >= sizeof(DIPROPDWORD)) {
            DIPROPDWORD* d = reinterpret_cast<DIPROPDWORD*>(header);
            if (id == size_t(&DIPROP_FFGAIN)) return d->dwData = DWORD(g_gain * 10000.0f), DI_OK;
            if (id == size_t(&DIPROP_AUTOCENTER)) return d->dwData = autocenter_, DI_OK;
            if (id == size_t(&DIPROP_DEADZONE) || id == size_t(&DIPROP_SATURATION))
                return d->dwData = id == size_t(&DIPROP_DEADZONE) ? 0u : 10000u, DI_OK;
            if (id == size_t(&DIPROP_BUFFERSIZE)) return d->dwData = 0, DI_OK;
            if (id == size_t(&DIPROP_AXISMODE)) return d->dwData = DIPROPAXISMODE_ABS, DI_OK;
            if (id == size_t(&DIPROP_GRANULARITY)) return d->dwData = 1, DI_OK;
            if (id == size_t(&DIPROP_FFLOAD)) return d->dwData = 0, DI_OK;
        }
        return DIERR_UNSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE SetProperty(REFGUID which, LPCDIPROPHEADER header) override {
        if (!header) return E_POINTER;
        const size_t id = reinterpret_cast<size_t>(&which);
        if (id == size_t(&DIPROP_RANGE) && header->dwSize >= sizeof(DIPROPRANGE)) {
            const DIPROPRANGE* r = reinterpret_cast<const DIPROPRANGE*>(header);
            for (int a = 0; a < 6; ++a)
                if (header->dwHow == DIPH_DEVICE || axisOf(header) == a) range_[a][0] = r->lMin, range_[a][1] = r->lMax;
            return DI_OK;
        }
        if (header->dwSize >= sizeof(DIPROPDWORD)) {
            const DIPROPDWORD* d = reinterpret_cast<const DIPROPDWORD*>(header);
            if (id == size_t(&DIPROP_FFGAIN)) {
                g_gain = std::clamp(float(d->dwData) / 10000.0f, 0.0f, 1.0f);
                logf("vpad: force feedback gain %lu\n", d->dwData);
            } else if (id == size_t(&DIPROP_AUTOCENTER)) {
                autocenter_ = d->dwData;
            }
        }
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE Acquire() override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE Unacquire() override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE GetDeviceState(DWORD size, LPVOID data) override {
        if (!data) return E_POINTER;
        if (size != sizeof(DIJOYSTATE) && size != sizeof(DIJOYSTATE2)) return DIERR_INVALIDPARAM;
        std::memset(data, 0, size);
        DIJOYSTATE* s = static_cast<DIJOYSTATE*>(data);
        // The game's actions as EP1ReTraced's layout gives them (at rest while EP1ReTraced's menu or photo mode has the
        // input), on the objects the game's fixed joystick mapping reads (writeControls): X turn, Y pitch, Z the
        // throttle (from the middle to the low end, as Windows gives an Xbox pad's right trigger), Ry and Rz
        // at rest (the brake is its button), Rx the roll (to the right: the high end, as the game reads it); the
        // buttons the actions.
        const Swe1rPicture* b = g_block;
        const bool live = padLive() && !g_held;
        float turn = 0.0f, pitch = 0.0f, roll = 0.0f, throttle = 0.0f;
        uint32_t actions = 0;
        if (live) {
            turn = std::clamp(float(b->padAxes[0]) / 32767.0f, -1.0f, 1.0f);
            pitch = std::clamp(float(b->padAxes[1]) / 32767.0f, -1.0f, 1.0f);
            roll = std::clamp(float(b->padAxes[2]) / 32767.0f, -1.0f, 1.0f);
            throttle = std::clamp(float(b->padAxes[5]) / 32767.0f, 0.0f, 1.0f);
            actions = b->padButtons;
        }
        const float value[6] = {turn, pitch, -throttle, roll, 0.0f, 0.0f}; // (Ry, Rz at rest)
        LONG* out[6] = {&s->lX, &s->lY, &s->lZ, &s->lRx, &s->lRy, &s->lRz};
        for (int a = 0; a < 6; ++a) {
            // (around the centre the game takes, lo + (hi - lo + 1) / 2, and as far from it to each side as
            // to the high end: -1 and 1 its -1 and 1 exactly; the low end itself it reads past -1, and drops)
            const LONG lo = range_[a][0], hi = range_[a][1];
            const LONG centre = lo + (hi - lo + 1) / 2;
            *out[a] = std::clamp(LONG(std::lround(double(centre) + double(hi - centre) * double(value[a]))), lo, hi);
        }
        for (DWORD& p : s->rgdwPOV) p = 0xFFFFFFFFu;
        for (int i = 0; i < Buttons; ++i) s->rgbButtons[i] = (i < SWE1R_ACTION_MENU && (actions & (1u << i))) ? 0x80 : 0;
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDeviceData(DWORD, LPDIDEVICEOBJECTDATA, LPDWORD count, DWORD) override {
        if (count) *count = 0; // (read by its state only)
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE SetDataFormat(LPCDIDATAFORMAT format) override {
        if (!format) return E_POINTER;
        if (format->dwDataSize != sizeof(DIJOYSTATE) && format->dwDataSize != sizeof(DIJOYSTATE2)) {
            logf("vpad: data format of %lu bytes not handled\n", format->dwDataSize);
            return DIERR_INVALIDPARAM;
        }
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE SetEventNotification(HANDLE) override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE SetCooperativeLevel(HWND, DWORD) override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE GetObjectInfo(LPDIDEVICEOBJECTINSTANCEA info, DWORD obj, DWORD how) override {
        if (!info) return E_POINTER;
        for (DWORD i = 0; i < 6 + 1 + Buttons; ++i) {
            DIDEVICEOBJECTINSTANCEA o;
            object(i, o);
            if ((how == DIPH_BYOFFSET && o.dwOfs == obj) || (how == DIPH_BYID && (o.dwType & 0x00ffffffu) == (obj & 0x00ffffffu))) {
                const DWORD size = info->dwSize ? std::min<DWORD>(info->dwSize, sizeof(o)) : sizeof(o);
                std::memcpy(info, &o, size);
                info->dwSize = size;
                return DI_OK;
            }
        }
        return DIERR_OBJECTNOTFOUND;
    }
    HRESULT STDMETHODCALLTYPE GetDeviceInfo(LPDIDEVICEINSTANCEA info) override {
        if (!info) return E_POINTER;
        DIDEVICEINSTANCEA d;
        instance(d);
        const DWORD size = info->dwSize ? std::min<DWORD>(info->dwSize, sizeof(d)) : sizeof(d);
        std::memcpy(info, &d, size);
        info->dwSize = size;
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE RunControlPanel(HWND, DWORD) override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE Initialize(HINSTANCE, DWORD, REFGUID) override { return DI_OK; }

    // IDirectInputDevice2A
    HRESULT STDMETHODCALLTYPE CreateEffect(REFGUID guid, LPCDIEFFECT e, LPDIRECTINPUTEFFECT* out, LPUNKNOWN) override {
        if (!out) return E_POINTER;
        // (one of a kind it does not know, Immersion's own "Slope": accepted, it plays nothing)
        if (kindOf(guid) == Kind::Unknown)
            logf("vpad: an effect of an unknown kind {%08lx-...} (kept, plays nothing)\n", guid.Data1);
        Effect* effect = new Effect(guid);
        if (e) effect->SetParameters(e, DIEP_ALLPARAMS & ~DIEP_START);
        effect->recognise();
        effect->describe("created");
        *out = effect;
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumEffects(LPDIENUMEFFECTSCALLBACKA callback, LPVOID ref, DWORD type) override {
        if (!callback) return E_POINTER;
        const GUID* all[] = {&GUID_ConstantForce, &GUID_RampForce, &GUID_Square, &GUID_Sine, &GUID_Triangle, &GUID_SawtoothUp,
                             &GUID_SawtoothDown, &GUID_Spring, &GUID_Damper, &GUID_Inertia, &GUID_Friction, &GUID_CustomForce};
        for (const GUID* g : all) {
            DIEFFECTINFOA info;
            effectInfo(*g, info);
            if (type != DIEFT_ALL && DIEFT_GETTYPE(info.dwEffType) != DIEFT_GETTYPE(type)) continue;
            if (callback(&info, ref) == DIENUM_STOP) break;
        }
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE GetEffectInfo(LPDIEFFECTINFOA info, REFGUID guid) override {
        if (!info) return E_POINTER;
        effectInfo(guid, *info);
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE GetForceFeedbackState(LPDWORD state) override {
        if (!state) return E_POINTER;
        *state = DIGFFS_POWERON | (g_actuators ? DIGFFS_ACTUATORSON : DIGFFS_ACTUATORSOFF) | (g_paused ? DIGFFS_PAUSED : 0u);
        EnterCriticalSection(&g_lock);
        if (g_effects.empty()) *state |= DIGFFS_EMPTY;
        LeaveCriticalSection(&g_lock);
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE SendForceFeedbackCommand(DWORD command) override {
        EnterCriticalSection(&g_lock);
        if (command & (DISFFC_RESET | DISFFC_STOPALL))
            for (Effect* e : g_effects) e->Stop();
        if (command & DISFFC_PAUSE) g_paused = true;
        if (command & DISFFC_CONTINUE) g_paused = false;
        if (command & DISFFC_SETACTUATORSON) g_actuators = true;
        if (command & DISFFC_SETACTUATORSOFF) g_actuators = false;
        LeaveCriticalSection(&g_lock);
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumCreatedEffectObjects(LPDIENUMCREATEDEFFECTOBJECTSCALLBACK callback, LPVOID ref, DWORD) override {
        if (!callback) return E_POINTER;
        EnterCriticalSection(&g_lock);
        const std::vector<Effect*> effects = g_effects;
        LeaveCriticalSection(&g_lock);
        for (Effect* e : effects)
            if (callback(e, ref) == DIENUM_STOP) break;
        return DI_OK;
    }
    HRESULT STDMETHODCALLTYPE Escape(LPDIEFFESCAPE) override { return DIERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE Poll() override { return DI_OK; }
    HRESULT STDMETHODCALLTYPE SendDeviceData(DWORD, LPCDIDEVICEOBJECTDATA, LPDWORD count, DWORD) override {
        if (count) *count = 0;
        return DI_OK;
    }
    // IDirectInputDevice7A
    HRESULT STDMETHODCALLTYPE EnumEffectsInFile(LPCSTR, LPDIENUMEFFECTSINFILECALLBACK, LPVOID, DWORD) override { return DIERR_UNSUPPORTED; }
    HRESULT STDMETHODCALLTYPE WriteEffectToFile(LPCSTR, DWORD, LPDIFILEEFFECT, DWORD) override { return DIERR_UNSUPPORTED; }

    static DWORD devType() { return DIDEVTYPE_JOYSTICK | (DIDEVTYPEJOYSTICK_GAMEPAD << 8); }
    static void instance(DIDEVICEINSTANCEA& d) {
        std::memset(&d, 0, sizeof(d));
        d.dwSize = sizeof(d);
        d.guidInstance = InstanceGuid;
        d.guidProduct = ProductGuid;
        d.dwDevType = devType();
        std::strncpy(d.tszInstanceName, Name, sizeof(d.tszInstanceName) - 1);
        std::strncpy(d.tszProductName, Name, sizeof(d.tszProductName) - 1);
        d.guidFFDriver = FFDriverGuid;
        d.wUsagePage = 1; // generic desktop
        d.wUsage = 5;     // game pad
    }

private:
    // Its objects: the six axes (the first two force feedback actuators), the hat, the buttons.
    void object(DWORD i, DIDEVICEOBJECTINSTANCEA& o) const {
        std::memset(&o, 0, sizeof(o));
        o.dwSize = sizeof(o);
        if (i < 6) {
            o.guidType = *AxisGuids[i];
            o.dwOfs = i * 4;
            o.dwType = DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(i) | (i < 2 ? DIDFT_FFACTUATOR : 0u);
            o.dwFlags = i < 2 ? DIDOI_FFACTUATOR : 0u;
            std::strncpy(o.tszName, AxisNames[i], sizeof(o.tszName) - 1);
            o.dwFFMaxForce = i < 2 ? 10000 : 0;
            o.dwFFForceResolution = i < 2 ? 1 : 0;
            o.wUsagePage = 1;
            o.wUsage = WORD(0x30 + i);
        } else if (i == 6) {
            o.guidType = GUID_POV;
            o.dwOfs = DIJOFS_POV(0);
            o.dwType = DIDFT_POV | DIDFT_MAKEINSTANCE(0);
            std::strncpy(o.tszName, "D-pad", sizeof(o.tszName) - 1);
            o.wUsagePage = 1;
            o.wUsage = 0x39;
        } else {
            const DWORD b = i - 7;
            o.guidType = GUID_Button;
            o.dwOfs = DIJOFS_BUTTON(b);
            o.dwType = DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(b);
            std::strncpy(o.tszName, ButtonNames[b], sizeof(o.tszName) - 1);
            o.wUsagePage = 9;
            o.wUsage = WORD(b + 1);
        }
    }
    int axisOf(LPCDIPROPHEADER h) const {
        for (DWORD i = 0; i < 6; ++i) {
            DIDEVICEOBJECTINSTANCEA o;
            object(i, o);
            if ((h->dwHow == DIPH_BYOFFSET && h->dwObj == o.dwOfs) || (h->dwHow == DIPH_BYID && (h->dwObj & 0x00ffffffu) == (o.dwType & 0x00ffffffu)))
                return int(i);
        }
        return -1;
    }
    static void effectInfo(REFGUID g, DIEFFECTINFOA& info) {
        std::memset(&info, 0, sizeof(info));
        info.dwSize = sizeof(info);
        info.guid = g;
        const Kind k = kindOf(g);
        DWORD type = k == Kind::Constant ? DIEFT_CONSTANTFORCE
                   : k == Kind::Ramp     ? DIEFT_RAMPFORCE
                   : k == Kind::Periodic ? DIEFT_PERIODIC
                   : k == Kind::Condition ? DIEFT_CONDITION
                                          : DIEFT_CUSTOMFORCE;
        if (k != Kind::Condition) type |= DIEFT_FFATTACK | DIEFT_FFFADE;
        else type |= DIEFT_SATURATION | DIEFT_POSNEGCOEFFICIENTS | DIEFT_POSNEGSATURATION | DIEFT_DEADBAND;
        type |= DIEFT_STARTDELAY;
        info.dwEffType = type;
        info.dwStaticParams = DIEP_ALLPARAMS;
        info.dwDynamicParams = DIEP_ALLPARAMS;
        std::strncpy(info.tszName, nameOf(g), sizeof(info.tszName) - 1);
    }

    LONG refs_ = 1;
    LONG range_[6][2];
    DWORD autocenter_ = DIPROPAUTOCENTER_ON;
};


// ---------------------------------------------------------------- the game's effect files

// One effect of the game's Immersion project files (data\bundle.fcr, bundle2.fcr: records of a size, a
// name, a type, then key / value strings): what is needed to recognise it when it is created.
struct Known {
    std::string name;
    Kind kind;
    DWORD duration; // microseconds, INFINITE
    LONG magnitude, period, coefficient;
    int category;
};
std::vector<Known> g_known;

int categoryOfName(const std::string& n) {
    auto is = [&](std::initializer_list<const char*> names) {
        for (const char* s : names)
            if (n == s) return true;
        return false;
    };
    if (n == "GForce") return SWE1R_FFB_GFORCES;
    if (n == "AutoCenter") return SWE1R_FFB_AUTOCENTER;
    if (n == "EngineRumble") return SWE1R_FFB_ENGINE;
    if (is({"GndCollision", "ObjCollision", "Crashing", "Explode", "Exploding", "Shockwave", "GndImpact", "HardLanding", "PodWake",
            "EnemyFire", "EnemyFire2", "SecondaryWeapon"}))
        return SWE1R_FFB_COLLISIONS;
    if (is({"EngineBlowOutLeft", "EngineFireLeft", "EnginePullLeft", "DeathRumble"})) return SWE1R_FFB_DAMAGE;
    if (is({"SlideSlip", "AirSlide", "SwampMuck", "IceSlide", "IceMass", "HeavySlideSlip"})) return SWE1R_FFB_TERRAIN;
    return SWE1R_FFB_POD_ACTIONS; // (acceleration, turbo, boost, repair, tow, roll, the pit, specials)
}

void readEffectFiles() {
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string dir(exe);
    dir = dir.substr(0, dir.find_last_of("\\/") + 1);
    for (const char* file : {"data\\bundle.fcr", "data\\bundle2.fcr"}) {
        FILE* f = std::fopen((dir + file).c_str(), "rb");
        if (!f) continue;
        std::vector<char> d;
        char chunk[4096];
        for (size_t n; (n = std::fread(chunk, 1, sizeof(chunk), f)) > 0;) d.insert(d.end(), chunk, chunk + n);
        std::fclose(f);
        for (size_t at = 8; at + 4 <= d.size();) {
            uint32_t size;
            std::memcpy(&size, &d[at], 4);
            if (size < 8 || at + size > d.size()) break;
            // name, type, then (a zero, a count) the key / value strings
            std::vector<std::string> s;
            for (size_t i = at + 4, start = i; i < at + size; ++i)
                if (d[i] == 0) s.emplace_back(&d[start], i - start), start = i + 1;
            at += size;
            if (s.size() < 2) continue;
            Known k{s[0], Kind::Unknown, INFINITE, 0, 0, 0, categoryOfName(s[0])};
            const std::string& type = s[1];
            k.kind = type == "Periodic" ? Kind::Periodic : type == "Vector Force" ? Kind::Constant : type == "Ramp" ? Kind::Ramp
                   : (type == "Spring" || type == "Damper" || type == "Inertia" || type == "Friction") ? Kind::Condition
                                                                                                       : Kind::Unknown;
            bool infinite = false;
            for (size_t i = 2; i + 1 < s.size(); ++i) {
                const std::string& key = s[i];
                const long v = std::atol(s[i + 1].c_str());
                if (key == "Duration") k.duration = DWORD(v);
                else if (key == "InfiniteDuration") infinite = v != 0;
                else if (key == "Magnitude") k.magnitude = v;
                else if (key == "Period") k.period = v;
                else if (key == "PosCoefficient") k.coefficient = v;
            }
            if (infinite) k.duration = INFINITE;
            g_known.push_back(k);
        }
    }
    logf("vpad: %zu effects known from the game's effect files\n", g_known.size());
}

int categoryOf(Kind kind, DWORD duration, const std::vector<BYTE>& params, const char*& name) {
    // The closest of its kind: the same duration first, then its magnitude, period or coefficient.
    LONG magnitude = 0, period = 0, coefficient = 0;
    if (kind == Kind::Periodic && params.size() >= sizeof(DIPERIODIC)) {
        const DIPERIODIC* p = reinterpret_cast<const DIPERIODIC*>(params.data());
        magnitude = LONG(p->dwMagnitude), period = LONG(p->dwPeriod);
    } else if (kind == Kind::Constant && params.size() >= sizeof(DICONSTANTFORCE)) {
        magnitude = std::labs(reinterpret_cast<const DICONSTANTFORCE*>(params.data())->lMagnitude);
    } else if (kind == Kind::Condition && params.size() >= sizeof(DICONDITION)) {
        coefficient = reinterpret_cast<const DICONDITION*>(params.data())->lPositiveCoefficient;
    }
    const Known* best = nullptr;
    double bestScore = 1e30;
    for (const Known& k : g_known) {
        if (k.kind != kind) continue;
        double score = (k.duration == duration ? 0.0 : 1e6) + std::fabs(double(k.magnitude - magnitude)) +
                       std::fabs(double(k.period - period)) * 0.01 + std::fabs(double(k.coefficient - coefficient));
        if (score < bestScore) bestScore = score, best = &k;
    }
    name = best ? best->name.c_str() : "?";
    return best ? best->category : SWE1R_FFB_OTHER;
}

// ---------------------------------------------------------------- the game's settings, set before it reads them

// Its fixed joystick mapping (the EP1ReTraced Gamepad's objects, as GetDeviceState fills them: each action a button
// of its own; EP1ReTraced's layout is where the controller is set) in its control map, the keyboard's and the
// mouse's kept; and its force feedback on with every category at full (EP1ReTraced's menu sets their strengths).
// The originals kept once beside them (.ep1retraced-original).
std::string gameDir() {
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string dir(exe);
    return dir.substr(0, dir.find_last_of("\\/") + 1);
}

std::string readText(const std::string& path) {
    std::string text;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
        char chunk[4096];
        for (size_t n; (n = std::fread(chunk, 1, sizeof(chunk), f)) > 0;) text.append(chunk, n);
        std::fclose(f);
    }
    return text;
}

void writeText(const std::string& path, const std::string& text) {
    const std::string original = path + ".ep1retraced-original";
    if (GetFileAttributesA(original.c_str()) == INVALID_FILE_ATTRIBUTES) CopyFileA(path.c_str(), original.c_str(), TRUE);
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
    }
}

void writeControls() {
    const std::string path = gameDir() + "data\\config\\current\\current_control.map";
    const std::string text = readText(path);
    if (text.empty()) return;
    auto line = [](const char* what, const char* rest) {
        char buffer[160];
        std::snprintf(buffer, sizeof(buffer), "JOYSTICK                    %-28s%s\n", what, rest);
        return std::string(buffer);
    };
    std::string joystick = "####### JOYSTICK MAPPINGS\n\n";
    const char* actions[10] = {"THRUST", "BRAKE", "BOOST", "REPAIR", "SLIDE", "SPECIAL", "CAMERA_CYCLE", "LOOK_BACK", "ROLL_LEFT", "ROLL_RIGHT"};
    for (int i = 0; i < 10; ++i) {
        char button[32], function[64];
        std::snprintf(button, sizeof(button), "BUTTON=%d", i + 1);
        std::snprintf(function, sizeof(function), "FUNCTION=%s", actions[i]);
        joystick += line(button, function);
    }
    joystick += line("AXIS=X", "FUNCTION=TURN");
    joystick += line("AXIS=Y", "FUNCTION=PITCH");
    joystick += line("AXIS=Z", "FUNCTION=ANALOG_THROTTLE");
    // (the game reads an axis' POSITIVE half from its low end: the stick to the right, Rx's high end, rolls right)
    joystick += line("AXIS=RX", "FUNCTION=ROLL_LEFT          AXIS_RANGE=POSITIVE");
    joystick += line("AXIS=RX", "FUNCTION=ROLL_RIGHT         AXIS_RANGE=NEGATIVE");
    joystick += "\n";
    joystick += line("AXIS=Y", "FLIP_AXIS");
    joystick += line("AXIS=Z", "FLIP_AXIS");
    joystick += line("ENABLED=TRUE", "");
    joystick += "\n\n";
    // (its joystick part replaced: from its heading to the next one)
    const size_t from = text.find("####### JOYSTICK MAPPINGS");
    const size_t to = from == std::string::npos ? std::string::npos : text.find("#######", from + 8);
    std::string out = from == std::string::npos ? joystick + text : text.substr(0, from) + joystick + (to == std::string::npos ? "" : text.substr(to));
    if (out != text) {
        writeText(path, out);
        logf("vpad: the game's joystick mapping set for the EP1ReTraced Gamepad\n");
    }
}

void writeForceFeedback() {
    const std::string path = gameDir() + "data\\config\\current\\force.cfg";
    std::string text = readText(path);
    if (text.empty()) return;
    const std::string want =
        "\n\n####### FORCEFEEDBACK SETTINGS\n\n"
        "FORCEFEEDBACK               STRENGTH=3                  \n"
        "FORCEFEEDBACK               AUTOCENTER=3                \n"
        "FORCEFEEDBACK               COLLISIONS=3                \n"
        "FORCEFEEDBACK               DAMAGE=3                    \n"
        "FORCEFEEDBACK               TERRAIN=3                   \n"
        "FORCEFEEDBACK               PODACTIONS=3                \n"
        "FORCEFEEDBACK               GFORCES=ON                  \n"
        "FORCEFEEDBACK               ENGINERUMBLE=ON             \n"
        "FORCEFEEDBACK               ENABLED=TRUE                \n"
        "\nend.\n";
    if (text != want) {
        writeText(path, want);
        logf("vpad: the game's force feedback on, every category at full (EP1ReTraced's menu sets their strengths)\n");
    }
}

// ---------------------------------------------------------------- the DirectInput object's methods

using CreateDeviceFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputA*, REFGUID, LPDIRECTINPUTDEVICEA*, LPUNKNOWN);
using EnumDevicesFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputA*, DWORD, LPDIENUMDEVICESCALLBACKA, LPVOID, DWORD);
using GetDeviceStatusFn = HRESULT(STDMETHODCALLTYPE*)(IDirectInputA*, REFGUID);
// Each method table's own (DirectInput may give each version its table).
struct Originals {
    void** vt;
    CreateDeviceFn createDevice;
    EnumDevicesFn enumDevices;
    GetDeviceStatusFn getDeviceStatus;
};
Originals g_originals[4];
int g_originalCount = 0;
const Originals* originalsOf(IDirectInputA* self) {
    void** vt = *reinterpret_cast<void***>(self);
    for (int i = 0; i < g_originalCount; ++i)
        if (g_originals[i].vt == vt) return &g_originals[i];
    return g_originalCount ? &g_originals[0] : nullptr;
}

HRESULT STDMETHODCALLTYPE hookCreateDevice(IDirectInputA* self, REFGUID guid, LPDIRECTINPUTDEVICEA* out, LPUNKNOWN outer) {
    if (guid == InstanceGuid || guid == ProductGuid) {
        if (!out) return E_POINTER;
        *out = reinterpret_cast<LPDIRECTINPUTDEVICEA>(static_cast<IDirectInputDevice7A*>(new Pad()));
        logf("vpad: the game opened the EP1ReTraced Gamepad\n");
        return DI_OK;
    }
    return originalsOf(self)->createDevice(self, guid, out, outer);
}

struct EnumContext {
    LPDIENUMDEVICESCALLBACKA callback;
    LPVOID ref;
    bool stopped;
};

BOOL CALLBACK forward(LPCDIDEVICEINSTANCEA d, LPVOID ref) {
    EnumContext* c = static_cast<EnumContext*>(ref);
    // The real controllers left out (ours stands for the one EP1ReTraced reads; a wheel's owner turns this off).
    if (g_hideReal && d && GET_DIDEVICE_TYPE(d->dwDevType) == DIDEVTYPE_JOYSTICK) {
        logf("vpad: %s left out of the game's devices\n", d->tszProductName);
        return DIENUM_CONTINUE;
    }
    const BOOL r = c->callback(d, c->ref);
    if (r == DIENUM_STOP) c->stopped = true;
    return r;
}

HRESULT STDMETHODCALLTYPE hookEnumDevices(IDirectInputA* self, DWORD type, LPDIENUMDEVICESCALLBACKA callback, LPVOID ref, DWORD flags) {
    const Originals* o = originalsOf(self);
    if (!callback) return o->enumDevices(self, type, callback, ref, flags);
    const DWORD kind = GET_DIDEVICE_TYPE(type);
    if (type == 0 || kind == DIDEVTYPE_JOYSTICK) {
        // Ours first (attached, force feedback: whatever the flags ask).
        DIDEVICEINSTANCEA d;
        Pad::instance(d);
        if (callback(&d, ref) == DIENUM_STOP) return DI_OK;
    }
    EnumContext c{callback, ref, false};
    // The real controllers left out: Windows not asked for them at all. Listing them (or everything) makes it read the
    // description of every USB device there is, and its old DirectInput crashes on some (DINPUT.dll+0x12941, seen on a
    // player's PC). The mouse and the keyboard, listed by their kind, need none of that.
    if (g_hideReal && (type == 0 || kind == DIDEVTYPE_JOYSTICK)) {
        if (type != 0) return DI_OK;
        const HRESULT mouse = o->enumDevices(self, DIDEVTYPE_MOUSE, forward, &c, flags);
        if (FAILED(mouse) || c.stopped) return mouse;
        return o->enumDevices(self, DIDEVTYPE_KEYBOARD, forward, &c, flags);
    }
    return o->enumDevices(self, type, forward, &c, flags);
}

HRESULT STDMETHODCALLTYPE hookGetDeviceStatus(IDirectInputA* self, REFGUID guid) {
    if (guid == InstanceGuid || guid == ProductGuid) return DI_OK;
    return originalsOf(self)->getDeviceStatus(self, guid);
}

void patch(void** vt, int slot, void* hook) {
    DWORD old;
    VirtualProtect(&vt[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    vt[slot] = hook;
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
}

// The game's DirectInputCreateA (its import, pointed here when the DLL loads: before any of the game's
// code runs), so that its DirectInput object has the hooks before it lists its devices.
using DirectInputCreateAFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, LPDIRECTINPUTA*, LPUNKNOWN);
DirectInputCreateAFn o_DirectInputCreateA = nullptr;

HRESULT WINAPI hookDirectInputCreateA(HINSTANCE instance, DWORD version, LPDIRECTINPUTA* out, LPUNKNOWN outer) {
    const HRESULT hr = o_DirectInputCreateA(instance, version, out, outer);
    if (SUCCEEDED(hr) && out && *out) install(reinterpret_cast<IDirectInputA*>(*out));
    return hr;
}

void patchGameImport() {
    BYTE* base = reinterpret_cast<BYTE*>(GetModuleHandleA(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;
    for (auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp(reinterpret_cast<const char*>(base + imp->Name), "dinput.dll") != 0) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            const char* name = reinterpret_cast<const char*>(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name);
            if (std::strcmp(name, "DirectInputCreateA") != 0) continue;
            o_DirectInputCreateA = reinterpret_cast<DirectInputCreateAFn>(slots->u1.Function);
            DWORD old;
            VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
            slots->u1.Function = reinterpret_cast<UINT_PTR>(hookDirectInputCreateA);
            VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
            return;
        }
    }
}

// EP1ReTraced's settings (its settings file: EP1RETRACED_SETTINGS in tests, else %APPDATA%\EP1ReTraced), [in the game].
int setting(const char* key, int fallback) {
    const std::string value = tracerSetting(key);
    return value.empty() ? fallback : std::atoi(value.c_str());
}

// Before the game's code runs: its joystick mapping and force feedback set (as EP1ReTraced's settings say), its
// effect files read.
void prepareGame() {
    g_hideReal = setting("padThroughTracer", 1) != 0;
    if (g_hideReal) writeControls();
    if (setting("ffbForceOn", 1) != 0) writeForceFeedback();
    readEffectFiles();
}

} // namespace

void install(IDirectInputA* ours) {
    if (!ours) return;
    static bool once = false;
    if (!once) {
        once = true;
        InitializeCriticalSection(&g_lock);
    }
    void** vt = *reinterpret_cast<void***>(ours);
    if (vt[3] == reinterpret_cast<void*>(hookCreateDevice) || g_originalCount == 4) return;
    g_originals[g_originalCount++] = {vt, reinterpret_cast<CreateDeviceFn>(vt[3]), reinterpret_cast<EnumDevicesFn>(vt[4]),
                                      reinterpret_cast<GetDeviceStatusFn>(vt[5])};
    patch(vt, 3, reinterpret_cast<void*>(hookCreateDevice));
    patch(vt, 4, reinterpret_cast<void*>(hookEnumDevices));
    patch(vt, 5, reinterpret_cast<void*>(hookGetDeviceStatus));
    logf("vpad: the EP1ReTraced Gamepad offered to the game (the real controllers %s)\n", g_hideReal ? "left out" : "kept");
}

void setBlock(Swe1rPicture* block) { g_block = block; }

void setHeld(bool held) { g_held = held; }

bool padLive() {
    const Swe1rPicture* b = g_block;
    return b && b->padConnected && int32_t(GetTickCount() - b->producerAlive) < 2000;
}

void frame() {
    Swe1rPicture* b = g_block;
    if (!b || !g_originalCount) return;
    // The effects playing now, as a controller can give them (the game's are made for a joystick that
    // pushes): fast shakes (the engine, a boost, under 50 ms a period) on the light motor; slow shakes
    // (impacts, crashes) on the heavy one and the trigger on their side; a push (acceleration, turbo,
    // an engine pulling) as a jolt when it starts, then a low rumble while it lasts; the conditions
    // as the triggers' resistance: a spring (the G-forces) the throttle's (right), mud and ice (dampers,
    // inertia, friction) both.
    float heavy = 0.0f, light = 0.0f, left = 0.0f, right = 0.0f, spring = 0.0f, muck = 0.0f;
    // The haptics' voices: a fast shake at its own frequency (its envelope's level); a slow one (an
    // actuator plays nothing under ~30 Hz) as a low carrier following its wave; a push as a thump at its
    // start, then a faint hum.
    struct Voice {
        float hz, level, side;
    };
    std::vector<Voice> voices;
    EnterCriticalSection(&g_lock);
    const double t = now();
    for (Effect* e : g_effects) {
        Effect::Now n = e->at(t);
        if (!n.on) continue;
        const float k = b->ffbGains[e->category] == 0xFFFFu ? 1.0f : float(b->ffbGains[e->category]) / 10000.0f;
        n.value *= k, n.amplitude *= k, n.condition *= k;
        if (e->kind() == Kind::Condition) {
            if (e->spring()) spring = std::max(spring, n.condition);
            else muck = std::max(muck, n.condition);
            continue;
        }
        const float a = std::fabs(n.value);
        float sideways = 0.0f; // (what goes to the trigger on its side)
        if (e->kind() == Kind::Periodic) {
            if (n.period < 0.05f) light += a;
            else heavy += a, sideways = a;
            const float hz = 1.0f / std::max(n.period, 1e-3f);
            if (hz >= 30.0f) voices.push_back({std::min(hz, 400.0f), n.amplitude, n.x});
            else voices.push_back({55.0f, a, n.x});
        } else {
            const float onset = n.age < 0.15f ? 1.0f - n.age / 0.15f : 0.0f;
            heavy += a * (0.2f + 0.8f * onset);
            light += a * 0.4f * onset;
            sideways = a * onset;
            voices.push_back({40.0f, a * (0.15f + 0.85f * onset), n.x});
        }
        if (n.x < 0.0f) left += sideways * -n.x;
        else right += sideways * n.x;
    }
    const float gain = g_actuators && !g_paused ? g_gain : 0.0f;
    LeaveCriticalSection(&g_lock);
    auto level = [&](float v) { return uint16_t(std::lround(std::clamp(v * gain, 0.0f, 1.0f) * 65535.0f)); };
    b->rumble[0] = level(heavy);
    b->rumble[1] = level(light);
    b->rumble[2] = level(left);
    b->rumble[3] = level(right);
    std::sort(voices.begin(), voices.end(), [](const Voice& p, const Voice& q) { return p.level > q.level; });
    for (int i = 0; i < 4; ++i) {
        const bool has = i < int(voices.size()) && voices[size_t(i)].level * gain > 0.002f;
        b->voices[i].hz = has ? uint16_t(std::lround(voices[size_t(i)].hz)) : 0;
        b->voices[i].level = has ? level(voices[size_t(i)].level) : 0;
        b->voices[i].side = has ? int16_t(std::lround(std::clamp(voices[size_t(i)].side, -1.0f, 1.0f) * 32767.0f)) : 0;
    }
    b->boostState = game::localBoostState();
    const bool driving = game::driving();
    if (driving != (b->padDriving != 0)) logf("pad: %s\n", driving ? "driving (the layout)" : "the game's menus (A, B, the D-pad)");
    b->padDriving = driving ? 1u : 0u;
    b->triggerResistance[0] = level(muck);
    b->triggerResistance[1] = level(spring * 0.5f + muck);
}

} // namespace vpad

// The DLL loading (before the game's code): the game's DirectInputCreateA import pointed at ours.
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID ending) {
    if (reason == DLL_PROCESS_ATTACH) {
        watchCrashes();
        vpad::patchGameImport();
        vpad::prepareGame();
        display::prepare(); // (the game's resolution and window, as EP1ReTraced's settings say)
    } else if (reason == DLL_PROCESS_DETACH && ending) {
        logf("the game has ended\n"); // (a crash: said above it)
    }
    return TRUE;
}
