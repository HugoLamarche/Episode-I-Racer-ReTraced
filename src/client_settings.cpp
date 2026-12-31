#include "client_settings.h"
#include "safe_write.h"

#include <sstream>

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace {

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
}

} // namespace

std::string ClientSettings::defaultPath() {
    char* appData = nullptr;
    size_t length = 0;
    std::filesystem::path dir(".");
    if (_dupenv_s(&appData, &length, "APPDATA") == 0 && appData && *appData) dir = std::filesystem::path(appData) / "EP1ReTraced";
    std::free(appData);
    return (dir / "settings.ini").string();
}

// Every section of the file (none when there is no file).
static std::map<std::string, ClientSettings::Section> readSections(const std::string& path) {
    std::map<std::string, ClientSettings::Section> sections;
    std::ifstream in(utf8Path(path));
    std::string line, current;
    while (in && std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line[0] == '[') {
            const size_t close = line.find(']');
            if (close != std::string::npos) current = trim(line.substr(1, close - 1));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos || current.empty()) continue;
        sections[current][trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
    }
    return sections;
}

void ClientSettings::load(const std::string& path, const std::string& section) {
    path_ = path;
    section_ = section;
    file_ = readSections(path);
    values_ = file_[section_];
    if (!values_.empty()) std::printf("Settings: %zu from %s [%s]\n", values_.size(), path.c_str(), section.c_str());
}

std::string ClientSettings::text(const char* key) const {
    const auto it = values_.find(key);
    return it == values_.end() ? std::string() : it->second;
}

float ClientSettings::number(const char* key, float fallback) const {
    const auto it = values_.find(key);
    return it == values_.end() ? fallback : float(std::atof(it->second.c_str()));
}

bool ClientSettings::flag(const char* key, bool fallback) const {
    const auto it = values_.find(key);
    return it == values_.end() ? fallback : std::atoi(it->second.c_str()) != 0;
}

bool ClientSettings::update(const Section& now) {
    if (!seen_) {
        seen_ = true;
        last_ = now;
        return false;
    }
    bool changed = false;
    for (const auto& [key, value] : now) {
        const auto before = last_.find(key);
        if (before != last_.end() && before->second == value) continue;
        values_[key] = value;
        changed = true;
    }
    last_ = now;
    const unsigned long long nowMs = GetTickCount64();
    if (changed) {
        dirty_ = true;
        changedAtMs_ = nowMs;
    }
    // (a second after the last change: a slider dragged is written once, when let go)
    if (!dirty_ || nowMs - changedAtMs_ < 1000) return false;
    flush();
    return true;
}

void ClientSettings::flush() {
    if (!dirty_) return;
    dirty_ = false;
    if (!save()) std::printf("Settings: could not write %s\n", path_.c_str());
}

bool ClientSettings::save() {
    // (the other context's section as the file has it now: another EP1ReTraced may have written it)
    file_ = readSections(path_);
    file_[section_] = values_;
    std::error_code error;
    const std::filesystem::path file(path_);
    if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path(), error);
    std::ostringstream out;
    if (!out) return false;
    out << "# EP1ReTraced's settings for this computer (the menu's Settings tab writes them when they change).\n";
    for (const auto& [name, section] : file_) {
        if (section.empty()) continue;
        out << "\n[" << name << "]\n";
        for (const auto& [key, value] : section) out << key << " = " << value << "\n";
    }
    return writeFileSafely(path_, out.str(), false); // (whole or not at all)
}
