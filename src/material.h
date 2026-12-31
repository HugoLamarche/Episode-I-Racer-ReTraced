#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

// A texture's finish, made at load time from its own colours (the game's textures have no maps
// of their own): roughness, metallic, emission and height (with a normal map from it), each
// through the same mask (evalMask) with its own settings, kept per texture in a JSON file.

// How much of a texel takes a map's value: a smoothstep over its luminance or saturation, times
// a colour key (Oklab distance), maybe inverted, then shaped again; the map's value is then
// mix(outMin, outMax, mask).
struct MaskParams {
    // Input
    int source = 0;             // 0 = luminance, 1 = saturation (HSV)
    float lo = 0.0f, hi = 1.0f; // input smoothstep
    bool invert = false;
    // Colour key: the texels near this colour (Oklab distance)
    bool useKey = false;
    bool invertKey = false;             // the texels away from the colour instead
    float key[3] = {1.0f, 1.0f, 1.0f}; // linear RGB
    float keyTol = 0.05f;               // in up to this distance
    float keySoft = 0.05f;              // fading out over this much more
    float keyLightWeight = 1.0f;        // the weight of the lightness (Oklab L) in the distance, 0..2
    // Output
    bool useOutCurve = false;
    float outLo = 0.0f, outHi = 1.0f;   // output smoothstep
    float outMin = 0.0f, outMax = 1.0f; // the map's value where the mask is 0 and 1
};

struct MaterialParams {
    MaterialParams();
    MaskParams roughness; // default flat 0.6
    MaskParams metallic;  // default flat 0
    MaskParams emissive;  // default off (outMax 0)
    MaskParams height;    // default flat 0.5
    float emissiveMultiplier = 1.0f;    // emitted radiance where the mask is 1 (a lamp is about 10)
    float emissiveSaturation = 0.25f;   // texels at least this saturated keep their own colour; the
                                        // greyer ones (a white core) take their saturated neighbours'
    bool emissiveUseTint = false;
    float emissiveTint[3] = {1.0f, 1.0f, 1.0f}; // linear RGB, instead of the texture's colours
    bool emissivePainted = false;       // the glow in the hue of the vertex colours besides (a sheet painted green over
                                        // one planet's gas, white over another's water)
    float halo = 0.0f;                  // how much the glow lights the rest of the texture round it
    float roughDetail = 0.0f;           // the texture's fine luminance detail added to its roughness
    float heightScale = 0.02f;          // the relief's depth (scene units) for parallax
    float normalStrength = 1.0f;
    int normalBlur = 0;                 // box blurs of the height before the normal map
    // Inside the game: the meshes with this texture stay the game's to draw (not path traced).
    bool gameDraws = false;
    // The effects with this texture path traced though they only blend light.
    bool traced = false;
    // Its alpha ignored (solid where the game sees through it).
    bool opaque = false;

    bool glows() const { return emissiveMultiplier > 0.0f && (emissive.outMax > 0.0f || emissive.outMin > 0.0f); }
};

// Per texture (the game's texture number, or a pseudo-texture like the light streaks).
using MaterialTable = std::map<int, MaterialParams>;

// A texture's settings for one of its uses (a mesh group, "model:node"), over the texture's: only
// the fields named (by their JSON names, "metallic.outMax", "halo"); the rest follows the texture.
struct MaterialOverride {
    MaterialParams values;
    std::set<std::string> fields;
};
using UseOverrides = std::map<std::string, MaterialOverride>; // by use
using UseTable = std::map<int, UseOverrides>;                  // by texture

// Named settings that textures are linked to: a linked texture's settings are its preset's, but
// the fields it overrides (own, by their JSON names) and its Surface settings (gameDraws, traced,
// opaque), always its own. The MaterialTable keeps each linked texture's settings as they come out
// (material::linked), so what reads the table needs nothing else.
// A preset can build on another (its base): its settings are then its base's as they come out, but
// the fields it overrides (baseOwn); the presets map keeps every preset's settings as they come out
// (material::resolvePresets), so what reads it needs nothing else.
struct MaterialPresets {
    std::map<std::string, MaterialParams> presets; // by name (their Surface settings unused)
    std::map<int, std::string> links;              // texture -> its preset's name
    std::map<int, std::set<std::string>> own;      // linked texture -> the fields it overrides (none: no entry)
    std::map<std::string, std::string> bases;      // preset -> the preset it builds on (none: no entry)
    std::map<std::string, std::set<std::string>> baseOwn; // a preset with a base -> the fields it overrides
    bool operator==(const MaterialPresets&) const;
};

namespace material {

float srgbToLinear(float c);
float linearToSrgb(float c);
float luminance(const float* rgbLinear);  // Rec. 709
float saturation(const float* rgbLinear); // HSV
// smoothstep that is a hard step at lo when hi <= lo.
float smoothStep(float lo, float hi, float x);
void rgbToOklab(const float* rgbLinear, float* lab);
// The mask (0..1) of a texel; the map's value is mix(p.outMin, p.outMax, mask).
float evalMask(const MaskParams& p, const float* rgbLinear);

// A texture's maps (each its size, RGBA8, row by row; a texture of 0 x 0 = untextured, made from
// a white texel as 1 x 1 maps):
//   surface:  r height, g roughness, b metallic (linear 0..1)
//   emissive: rgb its colour (sRGB, brightest channel 1), a the mask (linear); emitted radiance =
//             colour * mask * emissiveMultiplier
//   normal:   tangent space (u, v, out) * 0.5 + 0.5
// emissiveAverage: the mean emitted luminance (per unit of multiplier); flatHeight: no relief.
struct Maps {
    uint32_t width = 1, height = 1;
    std::vector<uint32_t> surface, emissive, normal;
    float emissiveAverage = 0.0f;
    bool flatHeight = true;
};
// texels: RGBA8 sRGB.
Maps generate(const uint32_t* texels, uint32_t width, uint32_t height, const MaterialParams& p);
// What a map's mask and value are at each texel, for the editor (which: 0 roughness, 1 metallic,
// 2 emissive, 3 height): mask and value 0..1 per texel.
void maskOf(const uint32_t* texels, uint32_t width, uint32_t height, const MaterialParams& p, int which,
            std::vector<float>& mask, std::vector<float>& value);

// The table as JSON: {"version": 1, "presets": {"<name>": {...only what differs from the defaults}},
// "textures": {"<texture>": {...only what differs from the defaults} or {"preset": "<name>", ...its
// own Surface settings}}, "uses": {"<texture>": {"<use>": {...only the fields it overrides}}}}.
bool load(const std::string& path, MaterialTable& table, UseTable& uses, MaterialPresets& presets, std::string& error);
bool save(const std::string& path, const MaterialTable& table, const UseTable& uses, const MaterialPresets& presets);
// p with own's Surface settings (gameDraws, traced, opaque): a preset, a paste or the defaults
// onto a texture.
MaterialParams withSurfaceOf(MaterialParams p, const MaterialParams& own);
// The Surface settings' names ("game", "traced", "opaque").
bool isSurfaceField(const std::string& name);
// A linked texture's settings: its preset's, with texture's own fields and Surface settings.
MaterialParams linked(const MaterialParams& preset, const MaterialParams& texture, const std::set<std::string>& own);
// Each preset with a base made again from it (bases first; a base missing or in a loop dropped: the
// preset keeps the settings it has, its own). only: just that preset and those built on it.
void resolvePresets(MaterialPresets& presets, const std::string& only = std::string());
// The presets built on name, directly or not (bases first).
std::vector<std::string> presetsBuiltOn(const MaterialPresets& presets, const std::string& name);
// A preset set to build on base (empty: on none, its settings as they are now its own), its own fields
// none yet. False (nothing changed) when base is missing or builds on the preset itself.
bool setPresetBase(MaterialPresets& presets, const std::string& name, const std::string& base);
// One texture's settings as JSON text (copy / paste), and back.
std::string toJson(const MaterialParams& p);
bool fromJson(const std::string& text, MaterialParams& p);
// Only the fields the text has, onto p as it is; present: those fields.
bool fromJsonOnto(const std::string& text, MaterialParams& p, std::set<std::string>& present);
bool isDefault(const MaterialParams& p);
// The fields that differ between before and after, set the same in target (the others left as
// they are): one edit carried to other textures.
void applyChange(const MaterialParams& before, const MaterialParams& after, MaterialParams& target);
// The names of the fields that differ between a and b.
std::set<std::string> changedFields(const MaterialParams& a, const MaterialParams& b);
// The named fields of from set the same in to.
void applyFields(const MaterialParams& from, const std::set<std::string>& fields, MaterialParams& to);
// A use's settings: the texture's, with its override's fields (none: the texture's).
MaterialParams effective(const MaterialParams& texture, const MaterialOverride* use);

// Checks the math (--material-selftest); prints each failure, returns whether all passed.
bool selfTest();

} // namespace material
