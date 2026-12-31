// How each SWE1R track looks in the path tracer (fog, sun, sky, exposure...): saved per track in
// a text file next to the other tweak files, with a [default] section for tracks without their own.
//
//   [default]
//   fog = 1
//   fogColour = 0.82 0.78 0.7
//   [115] Boonta Training Course
//   fogSun = 12
//
// A track's look is the default one with its own section's values on top.
#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace swe1r {

class LookFile {
public:
    using Section = std::map<std::string, std::string>; // key -> its value(s), as written

    bool load(const std::string& path);
    bool save(const std::string& path) const;

    // The default section and a track's own (empty when it has none).
    const Section& defaults() const { return section(DefaultName); }
    const Section& track(int model) const { return section(std::to_string(model)); }
    bool hasTrack(int model) const { return sections_.count(std::to_string(model)) != 0; }
    // A planet's (0 Tatooine ... 7 Malastare, TrackInfo::planet): between the default and its tracks' own, the
    // settings its tracks share ([planet:N]).
    const Section& planet(int planet) const { return section(planetName(planet)); }
    bool hasPlanet(int planet) const { return sections_.count(planetName(planet)) != 0; }
    void setPlanet(int planet, Section s, const std::string& title);
    void removePlanet(int planet);
    static std::string planetName(int planet) { return "planet:" + std::to_string(planet); }
    void setDefaults(Section s) { sections_[DefaultName] = std::move(s); }
    // `title` is written after the section's name (the track's name; the file only reads the number).
    void setTrack(int model, Section s, const std::string& title);
    void removeTrack(int model);
    // What `other` has that this has not (sections, keys in a section) added; this one's own kept.
    // The count of sections and keys added.
    int addMissing(const LookFile& other);

private:
    static constexpr const char* DefaultName = "default";
    const Section& section(const std::string& name) const;
    std::map<std::string, Section> sections_;
    std::map<std::string, std::string> titles_;
};

// Ties a look's keys to the settings they stand for: floats (one or more), integers and booleans.
class LookBinding {
public:
    void add(const char* key, float* values, int count = 1) { floats_.push_back({key, values, count}); }
    void add(const char* key, bool* value) { bools_.push_back({key, value}); }
    void add(const char* key, int* value) { ints_.push_back({key, value}); }
    // The settings from a section (keys it lacks are left as they are).
    void apply(const LookFile::Section& s) const;
    // The settings now, as a section.
    LookFile::Section capture() const;

private:
    struct Floats {
        const char* key;
        float* values;
        int count;
    };
    struct Bool {
        const char* key;
        bool* value;
    };
    struct Int {
        const char* key;
        int* value;
    };
    std::vector<Floats> floats_;
    std::vector<Bool> bools_;
    std::vector<Int> ints_;
};

} // namespace swe1r
