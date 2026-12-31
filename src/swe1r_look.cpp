#include "swe1r_look.h"
#include "safe_write.h"

#include <sstream>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace swe1r {

namespace {

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
}

} // namespace

bool LookFile::load(const std::string& path) {
    std::ifstream in(path);
    if (!in) return false;
    sections_.clear();
    titles_.clear();
    std::string line, current;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '[') {
            const size_t close = line.find(']');
            if (close == std::string::npos) continue;
            current = trim(line.substr(1, close - 1));
            sections_[current];
            titles_[current] = trim(line.substr(close + 1));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos || current.empty()) continue;
        sections_[current][trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
    }
    return true;
}

bool LookFile::save(const std::string& path) const {
    std::ostringstream out;
    out << "# How each track looks in EP1ReTraced: [default], then a planet's ([planet:N], what its tracks share), then a\n"
           "# section per track (its model number), each over the one before. Written by the Looks tab's Save buttons.\n";
    auto write = [&](const std::string& name) {
        auto it = sections_.find(name);
        if (it == sections_.end()) return;
        out << "\n[" << name << "]";
        auto title = titles_.find(name);
        if (title != titles_.end() && !title->second.empty()) out << " " << title->second;
        out << "\n";
        for (const auto& [key, value] : it->second) out << key << " = " << value << "\n";
    };
    write(DefaultName);
    for (int p = 0; p < 8; ++p) write(planetName(p));
    // Tracks by number.
    std::map<int, std::string> tracks;
    for (const auto& [name, s] : sections_)
        if (name != DefaultName && name.rfind("planet:", 0) != 0) tracks[std::atoi(name.c_str())] = name;
    for (const auto& [model, name] : tracks) write(name);
    return writeFileSafely(path, out.str(), true); // (whole or not at all; the last one as .bak)
}

void LookFile::setPlanet(int planet, Section s, const std::string& title) {
    sections_[planetName(planet)] = std::move(s);
    titles_[planetName(planet)] = title;
}

void LookFile::removePlanet(int planet) {
    sections_.erase(planetName(planet));
    titles_.erase(planetName(planet));
}

int LookFile::addMissing(const LookFile& other) {
    int added = 0;
    for (const auto& [name, section] : other.sections_) {
        const bool had = sections_.count(name) != 0;
        Section& mine = sections_[name];
        if (!had) {
            ++added;
            if (other.titles_.count(name)) titles_[name] = other.titles_.at(name);
        }
        for (const auto& [key, value] : section)
            if (mine.emplace(key, value).second && had) ++added;
    }
    return added;
}

void LookFile::setTrack(int model, Section s, const std::string& title) {
    const std::string name = std::to_string(model);
    sections_[name] = std::move(s);
    titles_[name] = title;
}

void LookFile::removeTrack(int model) {
    sections_.erase(std::to_string(model));
    titles_.erase(std::to_string(model));
}

const LookFile::Section& LookFile::section(const std::string& name) const {
    static const Section none;
    auto it = sections_.find(name);
    return it == sections_.end() ? none : it->second;
}

void LookBinding::apply(const LookFile::Section& s) const {
    for (const Floats& f : floats_) {
        auto it = s.find(f.key);
        if (it == s.end()) continue;
        std::istringstream in(it->second);
        for (int i = 0; i < f.count; ++i) {
            float v;
            if (!(in >> v)) break;
            f.values[i] = v;
        }
    }
    for (const Bool& b : bools_) {
        auto it = s.find(b.key);
        if (it != s.end()) *b.value = std::atoi(it->second.c_str()) != 0;
    }
    for (const Int& i : ints_) {
        auto it = s.find(i.key);
        if (it != s.end()) *i.value = std::atoi(it->second.c_str());
    }
}

LookFile::Section LookBinding::capture() const {
    LookFile::Section s;
    char buffer[32];
    for (const Floats& f : floats_) {
        std::string value;
        for (int i = 0; i < f.count; ++i) {
            std::snprintf(buffer, sizeof(buffer), "%g", f.values[i]);
            if (i) value += " ";
            value += buffer;
        }
        s[f.key] = value;
    }
    for (const Bool& b : bools_) s[b.key] = *b.value ? "1" : "0";
    for (const Int& i : ints_) s[i.key] = std::to_string(*i.value);
    return s;
}

} // namespace swe1r
