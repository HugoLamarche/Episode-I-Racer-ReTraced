#include "safe_write.h"

#include <windows.h>

#include <cstdio>
#include <filesystem>

bool writeFileSafely(const std::string& path, const std::string& contents, bool keepBackup) {
    const std::filesystem::path target = utf8Path(path);
    std::filesystem::path temporary = target;
    temporary += L".tmp";
    FILE* file = nullptr;
    if (_wfopen_s(&file, temporary.c_str(), L"wb") != 0 || !file) return false;
    const bool written = std::fwrite(contents.data(), 1, contents.size(), file) == contents.size() && std::fflush(file) == 0;
    const bool closed = std::fclose(file) == 0;
    if (!written || !closed) {
        DeleteFileW(temporary.c_str());
        return false;
    }
    if (keepBackup && GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::filesystem::path backup = target;
        backup += L".bak";
        CopyFileW(target.c_str(), backup.c_str(), FALSE); // (best effort)
    }
    if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        return false;
    }
    return true;
}
