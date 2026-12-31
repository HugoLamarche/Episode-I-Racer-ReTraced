#include "mesh_scene.h"

namespace {

using Affine = std::array<float, 12>; // rows A, B, C, T: p' = x*A + y*B + z*C + T

// a, then b.
Affine compose(const Affine& a, const Affine& b) {
    Affine r{};
    for (int row = 0; row < 4; ++row) {
        const float* v = &a[row * 3];
        for (int k = 0; k < 3; ++k) {
            r[row * 3 + k] = v[0] * b[k] + v[1] * b[3 + k] + v[2] * b[6 + k] + (row == 3 ? b[9 + k] : 0.0f);
        }
    }
    return r;
}

// The inverse of an affine transform.
Affine inverse(const Affine& a) {
    const float det = a[0] * (a[4] * a[8] - a[5] * a[7]) - a[1] * (a[3] * a[8] - a[5] * a[6]) + a[2] * (a[3] * a[7] - a[4] * a[6]);
    if (std::abs(det) < 1e-20f) return {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    const float k = 1.0f / det;
    Affine r{};
    r[0] = (a[4] * a[8] - a[5] * a[7]) * k;
    r[1] = (a[2] * a[7] - a[1] * a[8]) * k;
    r[2] = (a[1] * a[5] - a[2] * a[4]) * k;
    r[3] = (a[5] * a[6] - a[3] * a[8]) * k;
    r[4] = (a[0] * a[8] - a[2] * a[6]) * k;
    r[5] = (a[2] * a[3] - a[0] * a[5]) * k;
    r[6] = (a[3] * a[7] - a[4] * a[6]) * k;
    r[7] = (a[1] * a[6] - a[0] * a[7]) * k;
    r[8] = (a[0] * a[4] - a[1] * a[3]) * k;
    for (int c = 0; c < 3; ++c) r[9 + c] = -(a[9] * r[c] + a[10] * r[3 + c] + a[11] * r[6 + c]);
    return r;
}

Affine affine(const float* p) {
    Affine r;
    std::copy(p, p + 12, r.begin());
    return r;
}

// Where t falls between two keys of a looping track: the keys and the fraction between them.
void locate(const MeshTrack& track, float t, size_t& a, size_t& b, float& f) {
    size_t n = track.times.size();
    a = b = 0;
    f = 0.0f;
    if (n < 2) return;
    float duration = track.duration > 0.0f ? track.duration : track.times.back();
    if (duration > 0.0f) t = std::fmod(std::max(t, 0.0f), duration);
    if (t <= track.times[0]) return;
    if (t >= track.times[n - 1]) {
        a = b = n - 1;
        return;
    }
    b = size_t(std::upper_bound(track.times.begin(), track.times.end(), t) - track.times.begin());
    a = b - 1;
    float span = track.times[b] - track.times[a];
    f = span > 0.0f ? (t - track.times[a]) / span : 0.0f;
}

std::array<float, 4> axisAngleQuaternion(const float* key) {
    float len = std::sqrt(key[0] * key[0] + key[1] * key[1] + key[2] * key[2]);
    if (len < 1e-8f) return {0.0f, 0.0f, 0.0f, 1.0f};
    float half = 0.5f * key[3] * 3.14159265358979f / 180.0f, s = std::sin(half) / len;
    return {key[0] * s, key[1] * s, key[2] * s, std::cos(half)};
}

} // namespace

void MeshScene::animate(float t, std::vector<std::array<float, 12>>& groupTransforms, const std::vector<MeshNodePlace>* game) {
    // Each animated node's transform in source space, parents before children.
    std::vector<Affine> world(animatedNodes.size());
    for (size_t i = 0; i < animatedNodes.size(); ++i) {
        if (game && i < game->size() && (*game)[i].known) {
            world[i] = (*game)[i].world;
            continue;
        }
        const MeshAnimatedNode& node = animatedNodes[i];
        Affine local = node.rest;
        if (node.rotationTrack >= 0) {
            // Interpolated as quaternions (shortest way); rows = the rotation transposed.
            const MeshTrack& track = tracks[size_t(node.rotationTrack)];
            size_t a, b;
            float f;
            locate(track, t, a, b, f);
            auto qa = axisAngleQuaternion(&track.values[a * 4]), qb = axisAngleQuaternion(&track.values[b * 4]);
            float dot = qa[0] * qb[0] + qa[1] * qb[1] + qa[2] * qb[2] + qa[3] * qb[3];
            if (dot < 0.0f) {
                for (float& c : qb) c = -c;
                dot = -dot;
            }
            std::array<float, 4> q;
            if (dot > 0.9995f) {
                for (int k = 0; k < 4; ++k) q[k] = qa[k] + (qb[k] - qa[k]) * f;
            } else {
                float theta = std::acos(dot), s = std::sin(theta);
                float wa = std::sin((1.0f - f) * theta) / s, wb = std::sin(f * theta) / s;
                for (int k = 0; k < 4; ++k) q[k] = qa[k] * wa + qb[k] * wb;
            }
            float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
            float x = q[0] / n, y = q[1] / n, z = q[2] / n, w = q[3] / n;
            // Column-vector rotation matrix R; row r of the node matrix is column r of R.
            float R[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                             {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                             {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) local[r * 3 + c] = R[c][r];
        }
        if (node.positionTrack >= 0) {
            const MeshTrack& track = tracks[size_t(node.positionTrack)];
            size_t a, b;
            float f;
            locate(track, t, a, b, f);
            for (int k = 0; k < 3; ++k) local[9 + k] = track.values[a * 3 + k] + (track.values[b * 3 + k] - track.values[a * 3 + k]) * f;
        }
        Affine m = compose(local, node.above);
        world[i] = node.parent >= 0 ? compose(m, world[size_t(node.parent)]) : m;
    }

    groupTransforms.assign(groups.size(), {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
    for (size_t i = 0; i < animatedNodes.size(); ++i) groupTransforms[animatedNodes[i].group] = groupTransform(world[i]);

    // Scrolling textures.
    for (const MeshFlipbook& flip : flipbooks) {
        if (flip.frames.empty() || flip.material >= materials.size()) continue;
        size_t k = 0;
        if (flip.model >= 0) {
            if (flip.shown < 0 || size_t(flip.shown) >= flip.frames.size()) continue; // (the game's choice)
            k = size_t(flip.shown);
        } else {
            const float at = flip.duration > 0.0f ? std::fmod(t, flip.duration) : 0.0f;
            while (k + 1 < flip.times.size() && flip.times[k + 1] <= at) ++k;
        }
        MeshMaterial& m = materials[flip.material];
        m.texelOffset = flip.frames[k][0];
        m.width = flip.frames[k][1];
        m.height = flip.frames[k][2];
        if (k < flip.frameMaps.size()) m.mapOffset = flip.frameMaps[k];
    }
    for (const MeshUvTrack& uv : uvTracks) {
        const MeshTrack& track = tracks[size_t(uv.track)];
        size_t a, b;
        float f;
        locate(track, t, a, b, f);
        materials[uv.material].uvOffset[uv.axis] = track.values[a] + (track.values[b] - track.values[a]) * f;
    }
}

namespace {

// A texture's maps for p (texels: RGBA8 sRGB, w x h; none untextured) written at out[at..]: the
// four maps of MeshMaterial::mapOffset. Returns their mean emitted luminance per unit of emission
// (the halo's included); relief: its height is not flat.
float writeMaps(std::vector<uint32_t>& out, size_t at, const uint32_t* texels, uint32_t w, uint32_t h,
                const MaterialParams& p, bool& relief) {
    const material::Maps maps = material::generate(texels, w, h, p);
    const size_t n = maps.surface.size();
    std::copy(maps.surface.begin(), maps.surface.end(), out.begin() + at);
    std::copy(maps.emissive.begin(), maps.emissive.end(), out.begin() + at + n);
    std::copy(maps.normal.begin(), maps.normal.end(), out.begin() + at + 2 * n);
    relief = !maps.flatHeight;
    uint32_t* glowOut = out.data() + at + 3 * n;
    std::fill(glowOut, glowOut + n, 0xFF000000u);
    if (!(p.halo > 0.0f && p.glows() && texels)) return maps.emissiveAverage;
    // The halo: the glow (its linear colour times its mask), blurred over about a sixteenth of
    // the texture (wrapping like it), lighting the texels that do not glow themselves.
    const int iw = int(maps.width), ih = int(maps.height);
    std::vector<float> glow(n * 3), tmp(n * 3), mask(n);
    for (size_t i = 0; i < n; ++i) {
        const uint32_t e = maps.emissive[i];
        mask[i] = float(e >> 24) / 255.0f;
        for (int k = 0; k < 3; ++k) glow[i * 3 + k] = material::srgbToLinear(float((e >> (8 * k)) & 255u) / 255.0f) * mask[i];
    }
    auto blur = [&](int radius, bool alongX) {
        for (int y = 0; y < ih; ++y)
            for (int x = 0; x < iw; ++x)
                for (int k = 0; k < 3; ++k) {
                    float sum = 0.0f;
                    for (int d = -radius; d <= radius; ++d) {
                        int sx = alongX ? ((x + d) % iw + iw) % iw : x, sy = alongX ? y : ((y + d) % ih + ih) % ih;
                        sum += glow[(size_t(sy) * iw + sx) * 3 + k];
                    }
                    tmp[(size_t(y) * iw + x) * 3 + k] = sum / float(2 * radius + 1);
                }
        glow.swap(tmp);
    };
    for (int pass = 0; pass < 3; ++pass) {
        blur(std::max(1, iw / 16), true);
        blur(std::max(1, ih / 16), false);
    }
    double sum = 0.0;
    auto byte = [](float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    for (size_t i = 0; i < n; ++i) {
        const float* g = &glow[i * 3];
        glowOut[i] = byte(g[0]) | byte(g[1]) << 8 | byte(g[2]) << 16 | 0xFF000000u;
        float own[3];
        for (int k = 0; k < 3; ++k) own[k] = material::srgbToLinear(float((texels[i] >> (8 * k)) & 255u) / 255.0f);
        const float lit[3] = {own[0] * g[0], own[1] * g[1], own[2] * g[2]};
        sum += material::luminance(lit) * (1.0f - mask[i]);
    }
    return maps.emissiveAverage + float(sum / double(n)) * p.halo;
}

// A material's finish from its texture's settings and its maps (made with them).
void setFinish(MeshMaterial& m, const MaterialParams& p, float average, bool relief) {
    m.emission = p.glows() ? p.emissiveMultiplier : 0.0f;
    m.halo = p.halo;
    m.flags = relief ? (m.flags | MeshRelief) : (m.flags & ~uint32_t(MeshRelief));
    m.flags = p.emissivePainted ? (m.flags | MeshGlowPainted) : (m.flags & ~uint32_t(MeshGlowPainted));
    m.heightScale = relief ? p.heightScale : 0.0f;
    m.emissionAverage = m.emission * average;
}

} // namespace

void MeshScene::applyMaterials(const MaterialTable& table, const UseTable& uses) {
    mapTexels.clear();
    mapsAt.clear();
    std::map<uint32_t, std::pair<float, bool>> made; // by map offset: average, relief
    auto maps = [&](int texture, const std::string& use, bool textured, uint32_t texelOffset, uint32_t w, uint32_t h,
                    const MaterialParams& p) {
        const std::tuple<int, uint32_t, std::string> key{texture, textured ? texelOffset : ~0u, use};
        auto it = mapsAt.find(key);
        if (it != mapsAt.end()) return it->second;
        const size_t n = textured ? size_t(w) * h : 1;
        const uint32_t at = uint32_t(mapTexels.size());
        mapTexels.resize(mapTexels.size() + 4 * n);
        bool relief = false;
        const float average =
            writeMaps(mapTexels, at, textured ? &texels[texelOffset] : nullptr, textured ? w : 0, textured ? h : 0, p, relief);
        made[at] = {average, relief};
        mapsAt[key] = at;
        return at;
    };
    // A material's settings: its texture's, with its use's own when it was made for one.
    auto paramsOf = [&](size_t material) {
        const int texture = material < materialTextures.size() ? materialTextures[material] : -1;
        auto it = table.find(texture);
        const MaterialParams base = it != table.end() ? it->second : MaterialParams{};
        const std::string& use = useOf(material);
        const MaterialOverride* own = nullptr;
        if (!use.empty())
            if (auto t = uses.find(texture); t != uses.end())
                if (auto u = t->second.find(use); u != t->second.end()) own = &u->second;
        return material::effective(base, own);
    };
    for (size_t i = 0; i < materials.size(); ++i) {
        MeshMaterial& m = materials[i];
        const MaterialParams p = paramsOf(i);
        const int texture = i < materialTextures.size() ? materialTextures[i] : -1;
        const bool textured = (m.flags & MeshTextured) && m.width && m.height;
        m.mapOffset = maps(texture, useOf(i), textured, m.texelOffset, m.width, m.height, p);
        setFinish(m, p, made[m.mapOffset].first, made[m.mapOffset].second);
    }
    for (MeshFlipbook& flip : flipbooks) {
        flip.frameMaps.clear();
        if (flip.material >= materials.size()) continue;
        const MaterialParams p = paramsOf(flip.material);
        const int texture = flip.material < materialTextures.size() ? materialTextures[flip.material] : -1;
        for (const auto& frame : flip.frames)
            flip.frameMaps.push_back(maps(texture, useOf(flip.material), true, frame[0], frame[1], frame[2], p));
    }
    if (mapTexels.empty()) mapTexels.push_back(0);
    buildLights();
}

std::pair<uint32_t, uint32_t> MeshScene::applyMaterial(int texture, const MaterialParams& texParams, const UseOverrides* uses,
                                                      bool lights) {
    uint32_t first = ~0u, end = 0;
    std::map<uint32_t, std::pair<float, bool>> made; // by map offset: average, relief
    // A use's settings: the texture's, with its own.
    auto paramsFor = [&](const std::string& use) {
        const MaterialOverride* own = nullptr;
        if (uses && !use.empty())
            if (auto u = uses->find(use); u != uses->end()) own = &u->second;
        return material::effective(texParams, own);
    };
    for (const auto& [key, at] : mapsAt) {
        const auto& [keyTexture, texelOffset, use] = key;
        if (keyTexture != texture) continue;
        // Its size: from a material or a flipbook frame with these texels.
        uint32_t w = 0, h = 0;
        const bool textured = texelOffset != ~0u;
        if (textured) {
            for (const MeshMaterial& m : materials)
                if (m.texelOffset == texelOffset && (m.flags & MeshTextured)) w = m.width, h = m.height;
            for (const MeshFlipbook& flip : flipbooks)
                for (const auto& frame : flip.frames)
                    if (frame[0] == texelOffset) w = frame[1], h = frame[2];
            if (!w || !h) continue;
        }
        bool relief = false;
        const float average = writeMaps(mapTexels, at, textured ? &texels[texelOffset] : nullptr, w, h, paramsFor(use), relief);
        made[at] = {average, relief};
        first = std::min(first, at);
        end = std::max(end, at + 4 * (textured ? w * h : 1u));
    }
    for (size_t i = 0; i < materials.size() && i < materialTextures.size(); ++i) {
        if (materialTextures[i] != texture) continue;
        const MaterialParams p = paramsFor(useOf(i));
        auto it = made.find(materials[i].mapOffset);
        if (it != made.end()) setFinish(materials[i], p, it->second.first, it->second.second);
        else setFinish(materials[i], p, 0.0f, false);
    }
    if (lights) buildLights();
    return first < end ? std::pair<uint32_t, uint32_t>{first, end - first} : std::pair<uint32_t, uint32_t>{0, 0};
}

void MeshScene::buildLights() {
    lightTriangles.clear();
    lightCdf.clear();
    double total = 0.0;
    // The static group only: an animated part's vertices are in its own frame.
    for (uint32_t t = 0; t < groups[0].triangleCount(); ++t) {
        float average = materials[triangleMaterials[t]].emissionAverage;
        if (average <= 0.0f) continue;
        float weight = triangleArea(t) * average;
        if (weight <= 0.0f) continue;
        total += weight;
        lightTriangles.push_back(t);
        lightCdf.push_back(float(total));
    }
    for (float& c : lightCdf) c = float(c / total);
    lightPower = float(total);
    movingLights.assign(groups.size(), {});
    for (const MeshPlacedGroup& p : placedGroups) {
        const MeshGroup& g = groups[p.group];
        for (uint32_t t = g.firstTriangle; t < g.firstTriangle + g.triangleCount(); ++t)
            if (materials[triangleMaterials[t]].emissionAverage > 0.0f) movingLights[p.group].push_back(t);
    }
}

std::array<float, 12> MeshScene::gameNodeWorld(const MeshGameGroup& g, const float* transform) const {
    // The game's transform = below, then the node's: the node's = below's inverse, then the game's.
    return compose(inverse(g.below), affine(transform));
}

std::array<float, 12> MeshScene::skyPieceMotion(size_t piece, const float* now, const float* anchorNow) const {
    // Where the game puts the sky (P): the still piece's transform = its chain at rest (none: the
    // dome is right below the sky's node), then P. The piece's chain now = its transform, P undone;
    // from now back to rest: that chain undone, then its chain at rest.
    const Affine chain = compose(affine(now), inverse(affine(anchorNow)));
    std::array<float, 12> m = groupTransform(compose(inverse(chain), skyPieces[piece].rest));
    for (int r = 0; r < 3; ++r) m[size_t(r * 4 + 3)] -= sourceShift[r]; // (the sky has no shift)
    return m;
}

std::array<float, 12> MeshScene::groupTransform(const std::array<float, 12>& w) const {
    // Into scene space: vertices are stored as s * Axes * p (p in the node's frame), so the
    // instance transform is Axes * W * Axes^T (W column-major) with s * Axes * T + shift.
    std::array<float, 12> out{};
    const float* X = sourceAxes; // column-major: X[c * 3 + r]
    float W[3][3]; // column-vector form: W[r][c] = row c of the node matrix, component r
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) W[r][c] = w[size_t(c * 3 + r)];
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            float sum = 0.0f; // (X W X^T)[r][c]
            for (int i2 = 0; i2 < 3; ++i2)
                for (int j = 0; j < 3; ++j) sum += X[i2 * 3 + r] * W[i2][j] * X[j * 3 + c];
            out[size_t(r * 4 + c)] = sum;
        }
        float t3 = X[0 * 3 + r] * w[9] + X[1 * 3 + r] * w[10] + X[2 * 3 + r] * w[11];
        out[size_t(r * 4 + 3)] = sourceScale * t3 + sourceShift[r];
    }
    return out;
}

void MeshOccluder::build(const MeshScene& scene, int skipTexture) {
    triangles_.clear();
    cellStart_.clear();
    cellTriangles_.clear();
    const MeshGroup& statics = scene.groups.empty() ? MeshGroup{} : scene.groups[0];
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (uint32_t t = statics.firstTriangle; t < statics.firstTriangle + statics.opaqueTriangles; ++t) {
        uint32_t material = scene.triangleMaterials[t];
        if (material < scene.materialTextures.size() && scene.materialTextures[material] == skipTexture) continue;
        std::array<float, 9> tri;
        for (int k = 0; k < 3; ++k)
            for (int a = 0; a < 3; ++a) {
                tri[size_t(k * 3 + a)] = scene.vertices[scene.indices[size_t(t) * 3 + size_t(k)]].position[a];
                lo[a] = std::min(lo[a], tri[size_t(k * 3 + a)]);
                hi[a] = std::max(hi[a], tri[size_t(k * 3 + a)]);
            }
        triangles_.push_back(tri);
    }
    if (triangles_.empty()) return;
    // About 96 cells along the longest side.
    float longest = std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2], 1e-3f});
    cell_ = longest / 96.0f;
    for (int a = 0; a < 3; ++a) {
        min_[a] = lo[a] - 1e-3f;
        dim_[a] = std::max(1, int(std::ceil((hi[a] - lo[a] + 2e-3f) / cell_)));
    }
    auto cellOf = [&](float p, int a) { return std::clamp(int((p - min_[a]) / cell_), 0, dim_[a] - 1); };
    const size_t cells = size_t(dim_[0]) * dim_[1] * dim_[2];
    std::vector<uint32_t> counts(cells + 1, 0);
    // Each triangle goes into every cell its box touches: counted, then filled.
    for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1) {
            cellStart_.assign(cells + 1, 0);
            for (size_t i = 0; i < cells; ++i) cellStart_[i + 1] = cellStart_[i] + counts[i];
            cellTriangles_.resize(cellStart_[cells]);
            std::fill(counts.begin(), counts.end(), 0u);
        }
        for (uint32_t i = 0; i < triangles_.size(); ++i) {
            const auto& t = triangles_[i];
            int c0[3], c1[3];
            for (int a = 0; a < 3; ++a) {
                c0[a] = cellOf(std::min({t[size_t(a)], t[size_t(3 + a)], t[size_t(6 + a)]}), a);
                c1[a] = cellOf(std::max({t[size_t(a)], t[size_t(3 + a)], t[size_t(6 + a)]}), a);
            }
            for (int z = c0[2]; z <= c1[2]; ++z)
                for (int y = c0[1]; y <= c1[1]; ++y)
                    for (int x = c0[0]; x <= c1[0]; ++x) {
                        size_t cell = (size_t(z) * dim_[1] + y) * dim_[0] + x;
                        if (pass == 1) cellTriangles_[cellStart_[cell] + counts[cell]] = i;
                        ++counts[cell];
                    }
        }
    }
}

bool MeshOccluder::blocked(const float from[3], const float to[3]) const {
    if (triangles_.empty()) return false;
    float d[3] = {to[0] - from[0], to[1] - from[1], to[2] - from[2]};
    auto hits = [&](const std::array<float, 9>& t) {
        // Moller-Trumbore, the segment as t in (0, 1).
        float e1[3] = {t[3] - t[0], t[4] - t[1], t[5] - t[2]}, e2[3] = {t[6] - t[0], t[7] - t[1], t[8] - t[2]};
        float p[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
        float det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2];
        if (std::fabs(det) < 1e-12f) return false;
        float s[3] = {from[0] - t[0], from[1] - t[1], from[2] - t[2]};
        float u = (s[0] * p[0] + s[1] * p[1] + s[2] * p[2]) / det;
        if (u < 0.0f || u > 1.0f) return false;
        float q[3] = {s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0]};
        float v = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) / det;
        if (v < 0.0f || u + v > 1.0f) return false;
        float h = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) / det;
        return h > 1e-4f && h < 1.0f - 1e-4f;
    };
    // Walk the grid cells along the segment (3D DDA).
    int c[3], step[3];
    float tMax[3], tDelta[3];
    for (int a = 0; a < 3; ++a) {
        c[a] = std::clamp(int((from[a] - min_[a]) / cell_), 0, dim_[a] - 1);
        step[a] = d[a] > 0.0f ? 1 : -1;
        float boundary = min_[a] + (c[a] + (d[a] > 0.0f ? 1 : 0)) * cell_;
        tMax[a] = std::fabs(d[a]) > 1e-12f ? (boundary - from[a]) / d[a] : 1e30f;
        tDelta[a] = std::fabs(d[a]) > 1e-12f ? cell_ / std::fabs(d[a]) : 1e30f;
    }
    for (int guard = 0; guard < 4096; ++guard) {
        size_t cell = (size_t(c[2]) * dim_[1] + c[1]) * dim_[0] + c[0];
        for (uint32_t i = cellStart_[cell]; i < cellStart_[cell + 1]; ++i)
            if (hits(triangles_[cellTriangles_[i]])) return true;
        int a = tMax[0] < tMax[1] ? (tMax[0] < tMax[2] ? 0 : 2) : (tMax[1] < tMax[2] ? 1 : 2);
        if (tMax[a] > 1.0f) break;
        c[a] += step[a];
        if (c[a] < 0 || c[a] >= dim_[a]) break;
        tMax[a] += tDelta[a];
    }
    return false;
}
