#pragma once

// Lights placed on a track (a cavern lit by lamps someone left there): point lights, each a colour, a power, a
// range (its light smoothly gone there) and a size (its shadows' softness), its bulb seen or not. Kept with the
// track's look (swe1r_looks.txt, its own section: light1 = x y z  r g b  power range size bulb), in game units
// (the scene's scale may change, they stay where they were put); placed, picked and removed in the Looks tab.

#include "renderer.h"
#include "swe1r_look.h"

#include <vector>

struct MeshScene;

struct LevelLight {
    float position[3] = {0.0f, 0.0f, 0.0f}; // game units
    float colour[3] = {1.0f, 0.55f, 0.35f};  // linear RGB (0..1)
    float power = 1.0f;                      // 1: daylight's irradiance 10 game units from it
    float range = 80.0f;                     // game units: its light smoothly gone there
    float size = 0.5f;                       // its radius, game units (soft shadows; the bulb's size)
    bool bulb = false;                       // the bulb seen (a glowing sphere)
};

namespace levellights {

constexpr size_t MaxLights = 64; // (the shaders')

// A look section's lights (its lightN keys, in order), and the lights written into one (its lightN keys replaced).
std::vector<LevelLight> read(const swe1r::LookFile::Section& section);
void write(const std::vector<LevelLight>& lights, swe1r::LookFile::Section& section);

// Game units to the scene's and back (MeshScene: sourceScale, sourceAxes, sourceShift).
void toScene(const MeshScene& scene, const float game[3], float out[3]);
void toGame(const MeshScene& scene, const float sceneP[3], float out[3]);

// The frame's lights (daylight: the sun's irradiance as the scale of their power).
void fill(FrameConstants& fc, const std::vector<LevelLight>& lights, const MeshScene& scene, float daylight);

} // namespace levellights
