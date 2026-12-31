// This computer's own settings (how EP1ReTraced runs on its GPU and shows on its display: DLSS, the
// denoiser, VSync, HDR...), kept in the user's folder (%APPDATA%\EP1ReTraced\settings.ini), not with the
// game's data: one section for EP1ReTraced on its own, one for EP1ReTraced inside the game.
//
//   [standalone]
//   dlss = Performance
//   vsync = 1
//
// Only what was changed is written (a setting given on the command line for one run is not kept
// unless it is then changed in the menu).
#pragma once

#include <map>
#include <string>

class ClientSettings {
public:
    using Section = std::map<std::string, std::string>; // key -> value, as written

    // The file: --settings's, else %APPDATA%\EP1ReTraced\settings.ini (made when first saved).
    static std::string defaultPath();

    // section: "standalone" or "in the game".
    void load(const std::string& path, const std::string& section);
    const Section& values() const { return values_; }
    bool has(const char* key) const { return values_.count(key) != 0; }
    std::string text(const char* key) const;
    float number(const char* key, float fallback) const;
    bool flag(const char* key, bool fallback) const;

    // The settings now (all of them, each frame): those that changed since the last call kept, and
    // written to the file a second after the last change (not on every frame of a slider dragged).
    // The first call only remembers them. Returns whether it wrote.
    bool update(const Section& now);
    // Anything changed and not yet written: written now (at exit).
    void flush();
    const std::string& path() const { return path_; }

private:
    // The file read again (another EP1ReTraced's section as it is now), this one's put in, written whole.
    bool save();
    std::string path_, section_;
    std::map<std::string, Section> file_; // every section, as read (the other context's kept)
    Section values_;                      // this context's, as in the file
    Section last_;
    bool seen_ = false;
    bool dirty_ = false;
    unsigned long long changedAtMs_ = 0;
};
