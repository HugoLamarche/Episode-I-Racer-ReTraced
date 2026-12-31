#include "level_lights.h"

#include "mesh_scene.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace levellights {

std::vector<LevelLight> read(const swe1r::LookFile::Section& section) {
    std::vector<LevelLight> lights;
    for (int i = 1; lights.size() < MaxLights; ++i) {
        const auto found = section.find("light" + std::to_string(i));
        if (found == section.end()) break;
        LevelLight l;
        int bulb = 0;
        if (std::sscanf(found->second.c_str(), "%f %f %f %f %f %f %f %f %f %d", &l.position[0], &l.position[1], &l.position[2],
                        &l.colour[0], &l.colour[1], &l.colour[2], &l.power, &l.range, &l.size, &bulb) >= 9) {
            l.bulb = bulb != 0;
            lights.push_back(l);
        }
    }
    return lights;
}

void write(const std::vector<LevelLight>& lights, swe1r::LookFile::Section& section) {
    for (auto it = section.begin(); it != section.end();)
        it = it->first.rfind("light", 0) == 0 && it->first.size() > 5 && std::isdigit(static_cast<unsigned char>(it->first[5])) ? section.erase(it)
                                                                                                                                : std::next(it);
    for (size_t i = 0; i < lights.size() && i < MaxLights; ++i) {
        const LevelLight& l = lights[i];
        char text[256];
        std::snprintf(text, sizeof(text), "%.3f %.3f %.3f  %.3f %.3f %.3f  %.4g %.4g %.3g %d", l.position[0], l.position[1], l.position[2],
                      l.colour[0], l.colour[1], l.colour[2], l.power, l.range, l.size, l.bulb ? 1 : 0);
        section["light" + std::to_string(i + 1)] = text;
    }
}

void toScene(const MeshScene& scene, const float game[3], float out[3]) {
    const float* X = scene.sourceAxes; // column-major
    for (int r = 0; r < 3; ++r)
        out[r] = scene.sourceScale * (X[0 * 3 + r] * game[0] + X[1 * 3 + r] * game[1] + X[2 * 3 + r] * game[2]) + scene.sourceShift[r];
}

void toGame(const MeshScene& scene, const float sceneP[3], float out[3]) {
    const float* X = scene.sourceAxes; // (a rotation: its transpose undoes it)
    const float d[3] = {sceneP[0] - scene.sourceShift[0], sceneP[1] - scene.sourceShift[1], sceneP[2] - scene.sourceShift[2]};
    for (int c = 0; c < 3; ++c) out[c] = (X[c * 3 + 0] * d[0] + X[c * 3 + 1] * d[1] + X[c * 3 + 2] * d[2]) / std::max(scene.sourceScale, 1e-9f);
}

void fill(FrameConstants& fc, const std::vector<LevelLight>& lights, const MeshScene& scene, float daylight) {
    const float s = scene.sourceScale;
    const float reference = 10.0f * s; // (power 1: daylight 10 game units away)
    size_t n = 0;
    for (const LevelLight& l : lights) {
        if (n >= MaxLights) break;
        if (l.power <= 0.0f || l.range <= 0.0f) continue;
        float p[3];
        toScene(scene, l.position, p);
        const float intensity = l.power * daylight * reference * reference;
        const float radius = std::max(l.size, 0.01f) * s;
        for (int c = 0; c < 3; ++c) {
            fc.levelLightPos[n][c] = p[c];
            fc.levelLightColor[n][c] = std::max(l.colour[c], 0.0f) * intensity;
        }
        fc.levelLightPos[n][3] = l.bulb ? -radius : radius;
        fc.levelLightColor[n][3] = l.range * s;
        ++n;
    }
    fc.levelLights[0] = float(n);
}

} // namespace levellights
