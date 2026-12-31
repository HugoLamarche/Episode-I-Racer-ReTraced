#include "material.h"
#include "safe_write.h"

#include <charconv>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <type_traits>
#include <sstream>

MaterialParams::MaterialParams() {
    roughness.outMin = roughness.outMax = 0.6f;
    metallic.outMin = metallic.outMax = 0.0f;
    emissive.outMax = 0.0f;
    height.outMin = height.outMax = 0.5f;
}

namespace material {

float srgbToLinear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }

float linearToSrgb(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

float luminance(const float* c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; }

float saturation(const float* c) {
    const float hi = std::max(c[0], std::max(c[1], c[2])), lo = std::min(c[0], std::min(c[1], c[2]));
    return hi > 1e-6f ? (hi - lo) / hi : 0.0f;
}

float smoothStep(float lo, float hi, float x) {
    if (hi <= lo) return x < lo ? 0.0f : 1.0f;
    const float t = std::clamp((x - lo) / (hi - lo), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

void rgbToOklab(const float* c, float* lab) {
    const float l = std::cbrt(0.4122214708f * c[0] + 0.5363325363f * c[1] + 0.0514459929f * c[2]);
    const float m = std::cbrt(0.2119034982f * c[0] + 0.6806995451f * c[1] + 0.1073969566f * c[2]);
    const float s = std::cbrt(0.0883024619f * c[0] + 0.2817188376f * c[1] + 0.6299787005f * c[2]);
    lab[0] = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s;
    lab[1] = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s;
    lab[2] = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s;
}

float evalMask(const MaskParams& p, const float* rgb) {
    const float x = p.source == 0 ? luminance(rgb) : saturation(rgb);
    float m = smoothStep(p.lo, p.hi, x);
    if (p.useKey) {
        float a[3], b[3];
        rgbToOklab(rgb, a);
        rgbToOklab(p.key, b);
        const float dL = (a[0] - b[0]) * p.keyLightWeight, da = a[1] - b[1], db = a[2] - b[2];
        const float d = std::sqrt(dL * dL + da * da + db * db);
        const float near = 1.0f - smoothStep(p.keyTol, p.keyTol + p.keySoft, d);
        m *= p.invertKey ? 1.0f - near : near;
    }
    if (p.invert) m = 1.0f - m;
    if (p.useOutCurve) m = smoothStep(p.outLo, p.outHi, m);
    return m;
}

namespace {

uint32_t byte(float v) { return uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); }

// The texels in linear RGB (a white texel when untextured).
std::vector<float> linearTexels(const uint32_t* texels, uint32_t& w, uint32_t& h) {
    if (!texels || !w || !h) {
        w = h = 1;
        return {1.0f, 1.0f, 1.0f};
    }
    std::vector<float> rgb(size_t(w) * h * 3);
    for (size_t i = 0; i < size_t(w) * h; ++i)
        for (int k = 0; k < 3; ++k) rgb[i * 3 + k] = srgbToLinear(float((texels[i] >> (8 * k)) & 255u) / 255.0f);
    return rgb;
}

// A 3 x 3 box blur, wrapping like a tiling texture.
std::vector<float> blur3(const std::vector<float>& v, int w, int h) {
    std::vector<float> out(v.size());
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float sum = 0.0f;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) sum += v[size_t((y + dy + h) % h) * w + (x + dx + w) % w];
            out[size_t(y) * w + x] = sum / 9.0f;
        }
    return out;
}

} // namespace

void maskOf(const uint32_t* texels, uint32_t width, uint32_t height, const MaterialParams& p, int which,
            std::vector<float>& mask, std::vector<float>& value) {
    const std::vector<float> rgb = linearTexels(texels, width, height);
    const MaskParams* maps[4] = {&p.roughness, &p.metallic, &p.emissive, &p.height};
    const MaskParams& m = *maps[std::clamp(which, 0, 3)];
    const size_t n = size_t(width) * height;
    mask.resize(n);
    value.resize(n);
    for (size_t i = 0; i < n; ++i) {
        mask[i] = evalMask(m, &rgb[i * 3]);
        value[i] = m.outMin + (m.outMax - m.outMin) * mask[i];
    }
}

Maps generate(const uint32_t* texels, uint32_t width, uint32_t height, const MaterialParams& p) {
    Maps maps;
    const std::vector<float> rgb = linearTexels(texels, width, height);
    const int w = int(width), h = int(height);
    const size_t n = size_t(w) * h;
    maps.width = width;
    maps.height = height;
    auto value = [&](const MaskParams& m, size_t i) { return m.outMin + (m.outMax - m.outMin) * evalMask(m, &rgb[i * 3]); };

    // Height, then blurred.
    std::vector<float> heights(n);
    for (size_t i = 0; i < n; ++i) heights[i] = std::clamp(value(p.height, i), 0.0f, 1.0f);
    for (int pass = 0; pass < p.normalBlur; ++pass) heights = blur3(heights, w, h);
    const auto [lowest, highest] = std::minmax_element(heights.begin(), heights.end());
    maps.flatHeight = *highest - *lowest < 1e-4f;

    // Roughness with the texture's fine detail, and metallic.
    std::vector<float> detail(n, 0.0f);
    if (p.roughDetail != 0.0f) {
        std::vector<float> lum(n);
        for (size_t i = 0; i < n; ++i) lum[i] = luminance(&rgb[i * 3]);
        const std::vector<float> smooth = blur3(lum, w, h);
        for (size_t i = 0; i < n; ++i) detail[i] = p.roughDetail * (lum[i] - smooth[i]);
    }
    maps.surface.resize(n);
    for (size_t i = 0; i < n; ++i) {
        const float rough = std::clamp(value(p.roughness, i) + detail[i], 0.0f, 1.0f);
        const float metal = std::clamp(value(p.metallic, i), 0.0f, 1.0f);
        maps.surface[i] = byte(heights[i]) | byte(rough) << 8 | byte(metal) << 16 | 0xFF000000u;
    }

    // Emission: its mask, and its colour where the texture's own is saturated enough; the greyer
    // texels (a light's white core) take the colour of their saturated neighbours, spreading in.
    std::vector<float> mask(n), colour(n * 3);
    std::vector<char> known(n);
    for (size_t i = 0; i < n; ++i) {
        mask[i] = std::clamp(value(p.emissive, i), 0.0f, 1.0f);
        known[i] = saturation(&rgb[i * 3]) >= p.emissiveSaturation;
        std::copy_n(&rgb[i * 3], 3, &colour[i * 3]);
    }
    if (!p.emissiveUseTint && p.glows()) {
        for (int pass = 0; pass < 8; ++pass) {
            std::vector<char> next = known;
            std::vector<float> spread = colour;
            bool grew = false;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const size_t i = size_t(y) * w + x;
                    if (known[i]) continue;
                    float sum[3]{};
                    int count = 0;
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx) {
                            const size_t j = size_t((y + dy + h) % h) * w + (x + dx + w) % w;
                            if (j == i || !known[j]) continue;
                            for (int k = 0; k < 3; ++k) sum[k] += colour[j * 3 + k];
                            ++count;
                        }
                    if (!count) continue;
                    for (int k = 0; k < 3; ++k) spread[i * 3 + k] = sum[k] / float(count);
                    next[i] = 1;
                    grew = true;
                }
            known.swap(next);
            colour.swap(spread);
            if (!grew) break;
        }
    }
    maps.emissive.resize(n);
    double sum = 0.0;
    for (size_t i = 0; i < n; ++i) {
        float c[3];
        if (p.emissiveUseTint) std::copy_n(p.emissiveTint, 3, c);
        else {
            std::copy_n(&colour[i * 3], 3, c);
            const float peak = std::max(c[0], std::max(c[1], c[2]));
            for (float& v : c) v = peak > 1e-6f ? v / peak : 1.0f;
        }
        maps.emissive[i] = byte(linearToSrgb(c[0])) | byte(linearToSrgb(c[1])) << 8 | byte(linearToSrgb(c[2])) << 16 |
                           byte(mask[i]) << 24;
        // (as the shader will read it back)
        float stored[3];
        for (int k = 0; k < 3; ++k) stored[k] = srgbToLinear(float(byte(linearToSrgb(c[k]))) / 255.0f);
        sum += luminance(stored) * (float(byte(mask[i])) / 255.0f);
    }
    maps.emissiveAverage = float(sum / double(n));

    // The normal from the height's slopes (Sobel, wrapping).
    maps.normal.resize(n);
    auto at = [&](int x, int y) { return heights[size_t((y + h) % h) * w + (x + w) % w]; };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float gx = (at(x + 1, y - 1) + 2.0f * at(x + 1, y) + at(x + 1, y + 1)) -
                             (at(x - 1, y - 1) + 2.0f * at(x - 1, y) + at(x - 1, y + 1));
            const float gy = (at(x - 1, y + 1) + 2.0f * at(x, y + 1) + at(x + 1, y + 1)) -
                             (at(x - 1, y - 1) + 2.0f * at(x, y - 1) + at(x + 1, y - 1));
            float nx = -gx * 0.25f * p.normalStrength, ny = -gy * 0.25f * p.normalStrength, nz = 1.0f;
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            nx /= len, ny /= len, nz /= len;
            maps.normal[size_t(y) * w + x] = byte(nx * 0.5f + 0.5f) | byte(ny * 0.5f + 0.5f) << 8 | byte(nz * 0.5f + 0.5f) << 16 | 0xFF000000u;
        }
    return maps;
}

// ---------------------------------------------------------------- JSON

namespace {

// Just enough JSON for the table: objects, arrays, numbers, booleans and strings.
struct Json {
    enum Kind { Null, Bool, Number, String, Array, Object } kind = Null;
    bool boolean = false;
    double number = 0.0;
    std::string text;
    std::vector<Json> items;
    std::vector<std::pair<std::string, Json>> members;
    const Json* get(const std::string& key) const {
        for (const auto& [k, v] : members)
            if (k == key) return &v;
        return nullptr;
    }
};

struct Parser {
    const std::string& s;
    size_t i = 0;
    std::string error;
    void space() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    }
    bool fail(const char* what) {
        if (error.empty()) error = std::string(what) + " at character " + std::to_string(i);
        return false;
    }
    bool string(std::string& out) {
        if (s[i] != '"') return fail("expected a string");
        ++i;
        while (i < s.size() && s[i] != '"') {
            if (s[i] == '\\' && i + 1 < s.size()) ++i;
            out += s[i++];
        }
        if (i >= s.size()) return fail("unterminated string");
        ++i;
        return true;
    }
    bool value(Json& v) {
        space();
        if (i >= s.size()) return fail("unexpected end");
        const char c = s[i];
        if (c == '{') {
            v.kind = Json::Object;
            ++i;
            space();
            if (i < s.size() && s[i] == '}') return ++i, true;
            for (;;) {
                space();
                std::string key;
                if (!string(key)) return false;
                space();
                if (i >= s.size() || s[i] != ':') return fail("expected ':'");
                ++i;
                Json item;
                if (!value(item)) return false;
                v.members.emplace_back(std::move(key), std::move(item));
                space();
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                if (i < s.size() && s[i] == '}') return ++i, true;
                return fail("expected ',' or '}'");
            }
        }
        if (c == '[') {
            v.kind = Json::Array;
            ++i;
            space();
            if (i < s.size() && s[i] == ']') return ++i, true;
            for (;;) {
                Json item;
                if (!value(item)) return false;
                v.items.push_back(std::move(item));
                space();
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                if (i < s.size() && s[i] == ']') return ++i, true;
                return fail("expected ',' or ']'");
            }
        }
        if (c == '"') {
            v.kind = Json::String;
            return string(v.text);
        }
        if (s.compare(i, 4, "true") == 0) return v.kind = Json::Bool, v.boolean = true, i += 4, true;
        if (s.compare(i, 5, "false") == 0) return v.kind = Json::Bool, v.boolean = false, i += 5, true;
        if (s.compare(i, 4, "null") == 0) return i += 4, true;
        char* end = nullptr;
        v.number = std::strtod(s.c_str() + i, &end);
        if (end == s.c_str() + i) return fail("unexpected character");
        v.kind = Json::Number;
        i = size_t(end - s.c_str());
        return true;
    }
};

// One writer for both directions: each field with its JSON name, written when it differs from
// the default, read when present.
struct Writer {
    std::ostringstream out;
    bool first = true;
    std::string indent;
    void key(const char* name) {
        out << (first ? "" : ",") << "\n" << indent << '"' << name << "\": ";
        first = false;
    }
};

// A name as a JSON string ('"' and '\' escaped, control characters left out).
std::string quoted(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (static_cast<unsigned char>(c) < 32) continue;
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out + '"';
}

// The shortest text that reads back as the same float (0.3 stays "0.3": nothing lost when saved);
// not a number or infinite (never valid JSON): 0.
std::string number(float v) {
    if (!std::isfinite(v)) v = 0.0f;
    char buffer[32];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), v);
    return std::string(buffer, result.ptr);
}

template <typename Visit>
void fields(MaskParams& m, Visit&& visit) {
    visit("source", m.source);
    visit("lo", m.lo);
    visit("hi", m.hi);
    visit("invert", m.invert);
    visit("useKey", m.useKey);
    visit("invertKey", m.invertKey);
    visit("key", m.key);
    visit("keyTol", m.keyTol);
    visit("keySoft", m.keySoft);
    visit("keyLightWeight", m.keyLightWeight);
    visit("useOutCurve", m.useOutCurve);
    visit("outLo", m.outLo);
    visit("outHi", m.outHi);
    visit("outMin", m.outMin);
    visit("outMax", m.outMax);
}

template <typename Visit, typename VisitMask>
void fields(MaterialParams& p, Visit&& visit, VisitMask&& mask) {
    mask("roughness", p.roughness, MaterialParams().roughness);
    mask("metallic", p.metallic, MaterialParams().metallic);
    mask("emissive", p.emissive, MaterialParams().emissive);
    mask("height", p.height, MaterialParams().height);
    visit("emissiveMultiplier", p.emissiveMultiplier);
    visit("emissiveSaturation", p.emissiveSaturation);
    visit("emissiveUseTint", p.emissiveUseTint);
    visit("emissiveTint", p.emissiveTint);
    visit("emissivePainted", p.emissivePainted);
    visit("halo", p.halo);
    visit("roughDetail", p.roughDetail);
    visit("heightScale", p.heightScale);
    visit("normalStrength", p.normalStrength);
    visit("normalBlur", p.normalBlur);
    visit("game", p.gameDraws);
    visit("traced", p.traced);
    visit("opaque", p.opaque);
}

bool same(float a, float b) { return a == b; }
bool same(int a, int b) { return a == b; }
bool same(bool a, bool b) { return a == b; }
bool same(const float (&a)[3], const float (&b)[3]) { return a[0] == b[0] && a[1] == b[1] && a[2] == b[2]; }
void write(Writer& w, float v) { w.out << number(v); }
void write(Writer& w, int v) { w.out << v; }
void write(Writer& w, bool v) { w.out << (v ? "true" : "false"); }
void write(Writer& w, const float (&v)[3]) { w.out << '[' << number(v[0]) << ", " << number(v[1]) << ", " << number(v[2]) << ']'; }
void read(const Json& j, float& v) { if (j.kind == Json::Number) v = float(j.number); }
void read(const Json& j, int& v) { if (j.kind == Json::Number) v = int(j.number); }
void read(const Json& j, bool& v) { if (j.kind == Json::Bool) v = j.boolean; }
void assign(float& t, float v) { t = v; }
void assign(int& t, int v) { t = v; }
void assign(bool& t, bool v) { t = v; }
void assign(float (&t)[3], const float (&v)[3]) { std::copy_n(v, 3, t); }
void read(const Json& j, float (&v)[3]) {
    if (j.kind == Json::Array)
        for (size_t k = 0; k < 3 && k < j.items.size(); ++k) read(j.items[k], v[k]);
}

// The fields of p that differ from the defaults (or those named in only), as the members of an
// object (no braces).
void writeParams(Writer& w, const MaterialParams& params, const std::set<std::string>* only = nullptr) {
    MaterialParams p = params, defaults;
    MaterialParams* d = &defaults;
    // The defaults visited alongside: the same member in the defaults' object.
    auto offsetIn = [&](const void* member) { return size_t(static_cast<const char*>(member) - reinterpret_cast<const char*>(&p)); };
    fields(
        p,
        [&](const char* name, auto& v) {
            auto& base = *reinterpret_cast<std::remove_reference_t<decltype(v)>*>(reinterpret_cast<char*>(d) + offsetIn(&v));
            if (only ? !only->count(name) : same(v, base)) return;
            w.key(name);
            write(w, v);
        },
        [&](const char* name, MaskParams& m, const MaskParams& base) {
            MaskParams b = base;
            Writer inner;
            inner.indent = w.indent + "  ";
            fields(m, [&](const char* field, auto& v) {
                auto& bv = *reinterpret_cast<std::remove_reference_t<decltype(v)>*>(reinterpret_cast<char*>(&b) +
                                                                                   (reinterpret_cast<char*>(&v) - reinterpret_cast<char*>(&m)));
                if (only ? !only->count(std::string(name) + "." + field) : same(v, bv)) return;
                inner.key(field);
                write(inner, v);
            });
            if (inner.first) return;
            w.key(name);
            w.out << '{' << inner.out.str() << "\n" << w.indent << '}';
        });
}

// present: the names of the fields there.
void readParams(const Json& j, MaterialParams& p, std::set<std::string>* present = nullptr) {
    fields(
        p,
        [&](const char* name, auto& v) {
            if (const Json* f = j.get(name)) {
                read(*f, v);
                if (present) present->insert(name);
            }
        },
        [&](const char* name, MaskParams& m, const MaskParams&) {
            const Json* o = j.get(name);
            if (!o || o->kind != Json::Object) return;
            fields(m, [&](const char* field, auto& v) {
                if (const Json* f = o->get(field)) {
                    read(*f, v);
                    if (present) present->insert(std::string(name) + "." + field);
                }
            });
        });
}

// Each field of a with its name, and the same field (by its offset) in b and c.
template <typename F>
void eachField(const MaterialParams& a, const MaterialParams& b, MaterialParams& c, F&& f) {
    MaterialParams copy = a;
    auto visit = [&](const std::string& name, auto& v) {
        using T = std::remove_reference_t<decltype(v)>;
        const size_t at = size_t(reinterpret_cast<const char*>(&v) - reinterpret_cast<const char*>(&copy));
        f(name, static_cast<const T&>(v), *reinterpret_cast<const T*>(reinterpret_cast<const char*>(&b) + at),
          *reinterpret_cast<T*>(reinterpret_cast<char*>(&c) + at));
    };
    fields(
        copy, [&](const char* name, auto& v) { visit(name, v); },
        [&](const char* name, MaskParams& m, const MaskParams&) {
            fields(m, [&](const char* field, auto& v) { visit(std::string(name) + "." + field, v); });
        });
}

} // namespace

void applyChange(const MaterialParams& before, const MaterialParams& after, MaterialParams& target) {
    MaterialParams a = after;
    // Each field of a, and the same one (by its offset) in before and target.
    auto visit = [&](const char*, auto& v) {
        using T = std::remove_reference_t<decltype(v)>;
        const size_t at = size_t(reinterpret_cast<const char*>(&v) - reinterpret_cast<const char*>(&a));
        const T& was = *reinterpret_cast<const T*>(reinterpret_cast<const char*>(&before) + at);
        if (!same(v, was)) assign(*reinterpret_cast<T*>(reinterpret_cast<char*>(&target) + at), v);
    };
    fields(a, visit, [&](const char*, MaskParams& m, const MaskParams&) { fields(m, visit); });
}

std::set<std::string> changedFields(const MaterialParams& a, const MaterialParams& b) {
    std::set<std::string> names;
    MaterialParams unused;
    eachField(a, b, unused, [&](const std::string& name, const auto& x, const auto& y, auto&) {
        if (!same(x, y)) names.insert(name);
    });
    return names;
}

void applyFields(const MaterialParams& from, const std::set<std::string>& names, MaterialParams& to) {
    eachField(from, from, to, [&](const std::string& name, const auto& x, const auto&, auto& target) {
        if (names.count(name)) assign(target, x);
    });
}

MaterialParams withSurfaceOf(MaterialParams p, const MaterialParams& own) {
    p.gameDraws = own.gameDraws;
    p.traced = own.traced;
    p.opaque = own.opaque;
    return p;
}

bool isSurfaceField(const std::string& name) { return name == "game" || name == "traced" || name == "opaque"; }

MaterialParams linked(const MaterialParams& preset, const MaterialParams& texture, const std::set<std::string>& own) {
    MaterialParams p = preset;
    applyFields(texture, own, p);
    return withSurfaceOf(p, texture);
}

std::vector<std::string> presetsBuiltOn(const MaterialPresets& presets, const std::string& name) {
    std::vector<std::string> out;
    std::set<std::string> seen{name};
    for (size_t i = 0; i <= out.size(); ++i) {
        const std::string from = i == 0 ? name : out[i - 1];
        for (const auto& [preset, base] : presets.bases)
            if (base == from && seen.insert(preset).second) out.push_back(preset);
    }
    return out;
}

void resolvePresets(MaterialPresets& presets, const std::string& only) {
    // A base missing, or a loop: dropped.
    for (auto it = presets.bases.begin(); it != presets.bases.end();) {
        std::set<std::string> chain{it->first};
        std::string at = it->second;
        bool bad = false;
        while (true) {
            if (!presets.presets.count(at) || !chain.insert(at).second) {
                bad = true;
                break;
            }
            const auto next = presets.bases.find(at);
            if (next == presets.bases.end()) break;
            at = next->second;
        }
        if (bad) {
            presets.baseOwn.erase(it->first);
            it = presets.bases.erase(it);
        } else {
            ++it;
        }
    }
    std::vector<std::string> order;
    if (!only.empty()) {
        order = presetsBuiltOn(presets, only);
        if (presets.bases.count(only)) order.insert(order.begin(), only);
    } else {
        // Bases first: the presets without one, then those on them, and so on.
        std::set<std::string> done;
        for (const auto& [name, params] : presets.presets)
            if (!presets.bases.count(name)) done.insert(name);
        for (size_t added = 1; added;) {
            added = 0;
            for (const auto& [name, base] : presets.bases)
                if (!done.count(name) && done.count(base)) order.push_back(name), done.insert(name), ++added;
        }
    }
    static const std::set<std::string> none;
    for (const std::string& name : order) {
        const auto base = presets.bases.find(name);
        if (base == presets.bases.end()) continue;
        const auto own = presets.baseOwn.find(name);
        presets.presets[name] = withSurfaceOf(linked(presets.presets[base->second], presets.presets[name],
                                                     own != presets.baseOwn.end() ? own->second : none),
                                              MaterialParams());
    }
}

bool setPresetBase(MaterialPresets& presets, const std::string& name, const std::string& base) {
    if (!presets.presets.count(name)) return false;
    if (base.empty()) {
        presets.bases.erase(name);
        presets.baseOwn.erase(name);
        return true;
    }
    if (base == name || !presets.presets.count(base)) return false;
    const std::vector<std::string> above = presetsBuiltOn(presets, name);
    if (std::find(above.begin(), above.end(), base) != above.end()) return false;
    presets.bases[name] = base;
    presets.baseOwn.erase(name);
    resolvePresets(presets, name);
    return true;
}

MaterialParams effective(const MaterialParams& texture, const MaterialOverride* use) {
    MaterialParams p = texture;
    if (use) applyFields(use->values, use->fields, p);
    return p;
}

bool isDefault(const MaterialParams& p) {
    Writer w;
    writeParams(w, p);
    return w.first;
}

std::string toJson(const MaterialParams& p) {
    Writer w;
    w.indent = "  ";
    writeParams(w, p);
    return "{" + w.out.str() + "\n}\n";
}

bool fromJson(const std::string& text, MaterialParams& p) {
    Parser parser{text};
    Json j;
    if (!parser.value(j) || j.kind != Json::Object) return false;
    p = MaterialParams();
    readParams(j, p);
    return true;
}

bool fromJsonOnto(const std::string& text, MaterialParams& p, std::set<std::string>& present) {
    Parser parser{text};
    Json j;
    if (!parser.value(j) || j.kind != Json::Object) return false;
    readParams(j, p, &present);
    return true;
}

bool load(const std::string& path, MaterialTable& table, UseTable& uses, MaterialPresets& presets, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "cannot open " + path;
        return false;
    }
    std::stringstream text;
    text << file.rdbuf();
    const std::string s = text.str();
    Parser parser{s};
    Json root;
    if (!parser.value(root) || root.kind != Json::Object) {
        error = path + ": " + (parser.error.empty() ? "not a JSON object" : parser.error);
        return false;
    }
    presets = MaterialPresets();
    if (const Json* list = root.get("presets"); list && list->kind == Json::Object) {
        for (const auto& [name, value] : list->members) {
            if (value.kind != Json::Object) continue;
            MaterialParams p;
            std::set<std::string> present;
            readParams(value, p, &present);
            presets.presets[name] = withSurfaceOf(p, MaterialParams());
            // Built on another: the fields it has are its own, the rest its base's.
            if (const Json* base = value.get("base"); base && base->kind == Json::String) {
                presets.bases[name] = base->text;
                std::set<std::string> own;
                for (const std::string& f : present)
                    if (!isSurfaceField(f)) own.insert(f);
                if (!own.empty()) presets.baseOwn[name] = own;
            }
        }
        resolvePresets(presets);
    }
    table.clear();
    if (const Json* textures = root.get("textures"); textures && textures->kind == Json::Object) {
        for (const auto& [key, value] : textures->members) {
            if (value.kind != Json::Object) continue;
            const int texture = std::atoi(key.c_str());
            MaterialParams p;
            std::set<std::string> present;
            readParams(value, p, &present);
            // Linked: its preset's settings, but the fields it has (a preset not there: what the
            // entry has, its own).
            const Json* preset = value.get("preset");
            if (preset && preset->kind == Json::String && presets.presets.count(preset->text)) {
                presets.links[texture] = preset->text;
                std::set<std::string> own;
                for (const std::string& f : present)
                    if (!isSurfaceField(f)) own.insert(f);
                if (!own.empty()) presets.own[texture] = own;
                p = linked(presets.presets[preset->text], p, own);
            }
            table[texture] = p;
        }
    }
    uses.clear();
    if (const Json* textures = root.get("uses"); textures && textures->kind == Json::Object) {
        for (const auto& [texture, list] : textures->members) {
            if (list.kind != Json::Object) continue;
            for (const auto& [use, value] : list.members) {
                if (value.kind != Json::Object) continue;
                MaterialOverride o;
                readParams(value, o.values, &o.fields);
                if (!o.fields.empty()) uses[std::atoi(texture.c_str())][use] = o;
            }
        }
    }
    return true;
}

bool save(const std::string& path, const MaterialTable& table, const UseTable& uses, const MaterialPresets& presets) {
    std::ostringstream out;
    out << "{\n  \"version\": 1,";
    if (!presets.presets.empty()) {
        out << "\n  \"presets\": {";
        bool firstPreset = true;
        for (const auto& [name, params] : presets.presets) {
            Writer w;
            w.indent = "      ";
            if (const auto base = presets.bases.find(name); base != presets.bases.end()) {
                // Built on another: its base's name and the fields it overrides.
                w.key("base");
                w.out << quoted(base->second);
                const auto own = presets.baseOwn.find(name);
                const std::set<std::string> fields = own != presets.baseOwn.end() ? own->second : std::set<std::string>();
                writeParams(w, withSurfaceOf(params, MaterialParams()), &fields);
            } else {
                writeParams(w, withSurfaceOf(params, MaterialParams()));
            }
            out << (firstPreset ? "" : ",") << "\n    " << quoted(name) << ": {" << w.out.str() << (w.first ? "}" : "\n    }");
            firstPreset = false;
        }
        out << "\n  },";
    }
    out << "\n  \"textures\": {";
    bool first = true;
    std::set<int> textures;
    for (const auto& entry : table) textures.insert(entry.first);
    for (const auto& entry : presets.links) textures.insert(entry.first);
    for (int texture : textures) {
        const auto found = table.find(texture);
        const MaterialParams params = found != table.end() ? found->second : MaterialParams();
        Writer w;
        w.indent = "      ";
        if (const auto link = presets.links.find(texture); link != presets.links.end()) {
            // Linked: its preset's name, the fields it overrides and its Surface settings (those
            // not the defaults').
            w.key("preset");
            w.out << quoted(link->second);
            std::set<std::string> fields;
            if (const auto own = presets.own.find(texture); own != presets.own.end()) fields = own->second;
            for (const std::string& f : changedFields(MaterialParams(), params))
                if (isSurfaceField(f)) fields.insert(f);
            writeParams(w, params, &fields);
        } else {
            writeParams(w, params);
        }
        if (w.first) continue; // all defaults
        out << (first ? "" : ",") << "\n    \"" << texture << "\": {" << w.out.str() << "\n    }";
        first = false;
    }
    out << "\n  }";
    // The uses' own settings: only the fields each overrides.
    bool anyUse = false;
    for (const auto& [texture, list] : uses) {
        bool firstUse = true;
        for (const auto& [use, o] : list) {
            if (o.fields.empty()) continue;
            Writer w;
            w.indent = "        ";
            writeParams(w, o.values, &o.fields);
            if (w.first) continue;
            if (!anyUse) out << ",\n  \"uses\": {";
            if (firstUse) out << (anyUse ? "," : "") << "\n    \"" << texture << "\": {";
            out << (firstUse ? "" : ",") << "\n      \"" << use << "\": {" << w.out.str() << "\n      }";
            firstUse = false;
            anyUse = true;
        }
        if (!firstUse) out << "\n    }";
    }
    if (anyUse) out << "\n  }";
    out << "\n}\n";
    return writeFileSafely(path, out.str(), true); // (whole or not at all; the last one as .bak)
}

} // namespace material

bool MaterialPresets::operator==(const MaterialPresets& other) const {
    if (links != other.links || own != other.own || bases != other.bases || baseOwn != other.baseOwn ||
        presets.size() != other.presets.size())
        return false;
    for (const auto& [name, params] : presets) {
        const auto found = other.presets.find(name);
        if (found == other.presets.end() || !material::changedFields(params, found->second).empty()) return false;
    }
    return true;
}

namespace material {

// ---------------------------------------------------------------- checks

bool selfTest() {
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::printf("material self-test FAILED: %s\n", what);
            ++failures;
        }
    };
    auto near = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
    // smoothStep with hi <= lo: a hard step at lo.
    check(smoothStep(0.5f, 0.5f, 0.49f) == 0.0f && smoothStep(0.5f, 0.5f, 0.5f) == 1.0f, "hi == lo is a hard step");
    check(smoothStep(0.7f, 0.3f, 0.6f) == 0.0f && smoothStep(0.7f, 0.3f, 0.8f) == 1.0f, "hi < lo is a hard step at lo");
    check(near(smoothStep(0.0f, 1.0f, 0.5f), 0.5f), "smoothstep midpoint");
    // Oklab: identical colours are at distance 0; white has L = 1.
    const float orange[3] = {0.9f, 0.4f, 0.05f}, white[3] = {1.0f, 1.0f, 1.0f};
    float a[3], b[3];
    rgbToOklab(orange, a);
    rgbToOklab(orange, b);
    check(a[0] == b[0] && a[1] == b[1] && a[2] == b[2], "key distance 0 for identical colours");
    rgbToOklab(white, a);
    check(near(a[0], 1.0f) && std::fabs(a[1]) < 1e-3f && std::fabs(a[2]) < 1e-3f, "Oklab white");
    MaskParams m;
    m.useKey = true;
    std::copy_n(orange, 3, m.key);
    m.keyTol = 0.0f;
    m.keySoft = 0.01f;
    check(near(evalMask(m, orange), smoothStep(0.0f, 1.0f, luminance(orange))), "the key colour itself is fully in");
    check(evalMask(m, white) == 0.0f, "a far colour is out of the key");
    // The key inverted: its colour out, the rest in (still through the input range).
    m.invertKey = true;
    check(evalMask(m, orange) == 0.0f, "an inverted key leaves its colour out");
    check(near(evalMask(m, white), 1.0f), "an inverted key takes a far colour");
    // Invert.
    MaskParams inv;
    inv.invert = true;
    check(near(evalMask(inv, white), 0.0f), "invert white");
    const float black[3] = {0.0f, 0.0f, 0.0f};
    check(near(evalMask(inv, black), 1.0f), "invert black");
    // The white core of a flame takes the flame's colour.
    {
        const uint32_t o = 0xFF1060F0u; // sRGB (240, 96, 16): orange
        const uint32_t wt = 0xFFFFFFFFu;
        std::vector<uint32_t> flame = {o, o, o, o, o, wt, wt, o, o, wt, wt, o, o, o, o, o};
        MaterialParams p;
        p.emissive.outMax = 1.0f;
        Maps maps = generate(flame.data(), 4, 4, p);
        const uint32_t core = maps.emissive[5];
        const int r = int(core & 255u), g = int((core >> 8) & 255u), bl = int((core >> 16) & 255u);
        check(r == 255 && g < 200 && bl < 120, "a white-core flame emits a saturated colour");
    }
    // Defaults: flat roughness 0.6, metallic 0, no emission, flat height.
    {
        const uint32_t texel = 0xFF808080u;
        Maps maps = generate(&texel, 1, 1, MaterialParams());
        check(((maps.surface[0] >> 8) & 255u) == byte(0.6f) && ((maps.surface[0] >> 16) & 255u) == 0, "default surface");
        check((maps.emissive[0] >> 24) == 0 && maps.flatHeight, "default emission and height");
    }
    // JSON round trip of non-default fields; defaults write nothing.
    {
        MaterialParams p;
        p.metallic.outMax = 1.0f;
        p.metallic.useKey = true;
        p.metallic.key[1] = 0.25f;
        p.emissiveMultiplier = 12.5f;
        p.gameDraws = true;
        MaterialParams q;
        check(fromJson(toJson(p), q) && q.metallic.outMax == 1.0f && q.metallic.useKey && q.metallic.key[1] == 0.25f &&
                  q.emissiveMultiplier == 12.5f && q.gameDraws && q.roughness.outMax == 0.6f,
              "JSON round trip");
        check(isDefault(MaterialParams()) && !isDefault(p), "defaults write nothing");
        // A use's override: only the fields it names, written and read back as such.
        MaterialParams texture;
        texture.roughness.outMax = 0.2f;
        MaterialOverride use;
        use.values.metallic.outMax = 1.0f;
        use.fields = changedFields(MaterialParams(), use.values);
        const MaterialParams both = effective(texture, &use);
        check(use.fields == std::set<std::string>{"metallic.outMax"} && both.metallic.outMax == 1.0f && both.roughness.outMax == 0.2f,
              "a use overrides only its fields");
        {
            const std::string path = "material_selftest.json";
            // (and a preset: texture 7 linked to it, solid of its own)
            MaterialPresets presets;
            MaterialParams metal;
            metal.metallic.outMax = 0.9f;
            presets.presets["Metal \"panels\""] = metal;
            presets.links[7] = "Metal \"panels\"";
            presets.own[7] = {"halo"};
            MaterialParams seven = withSurfaceOf(metal, MaterialParams());
            seven.opaque = true;
            seven.halo = 0.5f;
            MaterialTable t{{5, texture}, {7, seven}};
            UseTable u{{5, {{"1:4096", use}}}};
            MaterialTable t2;
            UseTable u2;
            MaterialPresets presets2;
            std::string error;
            const bool ok = save(path, t, u, presets) && load(path, t2, u2, presets2, error);
            std::remove(path.c_str());
            check(ok && u2.count(5) && u2[5].count("1:4096") && u2[5]["1:4096"].fields == use.fields &&
                      u2[5]["1:4096"].values.metallic.outMax == 1.0f && t2[5].roughness.outMax == 0.2f,
                  "uses saved and loaded");
            check(ok && presets2 == presets && t2[7].metallic.outMax == 0.9f && t2[7].opaque && !t2[5].opaque && t2[7].halo == 0.5f,
                  "presets and links saved and loaded");
        }
        {
            // A preset built on another: the base's settings but its own field, saved and loaded so;
            // the base changed, it follows; a loop dropped.
            const std::string path = "material_selftest_base.json";
            MaterialPresets presets;
            MaterialParams floor;
            floor.normalStrength = 0.65f;
            floor.roughness.outMin = 0.48f;
            presets.presets["Desert Floor"] = floor;
            presets.presets["Ando Floor"] = MaterialParams();
            const bool based = setPresetBase(presets, "Ando Floor", "Desert Floor");
            presets.presets["Ando Floor"].roughness.outMin = 0.1f;
            presets.baseOwn["Ando Floor"] = {"roughness.outMin"};
            MaterialTable t, t2;
            UseTable u, u2;
            MaterialPresets presets2;
            std::string error;
            const bool ok = save(path, t, u, presets) && load(path, t2, u2, presets2, error);
            std::remove(path.c_str());
            const MaterialParams& ando = presets2.presets["Ando Floor"];
            check(based && ok && presets2 == presets && ando.normalStrength == 0.65f && ando.roughness.outMin == 0.1f,
                  "a preset built on another saved and loaded");
            presets2.presets["Desert Floor"].normalStrength = 2.0f;
            resolvePresets(presets2, "Desert Floor");
            check(presets2.presets["Ando Floor"].normalStrength == 2.0f && presets2.presets["Ando Floor"].roughness.outMin == 0.1f,
                  "a preset follows its base, but its own fields");
            check(!setPresetBase(presets2, "Desert Floor", "Ando Floor") && !presets2.bases.count("Desert Floor"),
                  "no preset built on one built on it");
        }
        // A change carried to another texture: only the fields that changed.
        MaterialParams before = p, after = p, other;
        after.metallic.keyTol = 0.2f;
        other.roughness.outMax = 0.3f;
        applyChange(before, after, other);
        check(other.metallic.keyTol == 0.2f && other.roughness.outMax == 0.3f && !other.metallic.useKey &&
                  other.emissiveMultiplier == 1.0f,
              "a change carried field by field");
    }
    std::printf("material self-test: %s\n", failures ? "FAILED" : "all passed");
    return failures == 0;
}

} // namespace material
