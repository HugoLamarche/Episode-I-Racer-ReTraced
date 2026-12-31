#pragma once

#include <filesystem>
#include <string>

// A path from UTF-8 text.
inline std::filesystem::path utf8Path(const std::string& text) {
    return std::filesystem::path(reinterpret_cast<const char8_t*>(text.c_str()));
}

// A file written whole or not at all: into <path>.tmp, then put in its place (the previous one kept
// as <path>.bak with keepBackup). A crash or a full disk while writing leaves the old file as it was,
// never a part of the new one. path: UTF-8.
bool writeFileSafely(const std::string& path, const std::string& contents, bool keepBackup);
