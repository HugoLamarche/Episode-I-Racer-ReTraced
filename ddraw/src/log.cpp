#include "common.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>

const char* modDir() {
    static std::string dir;
    if (dir.empty()) {
        char path[MAX_PATH];
        HMODULE self = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&modDir), &self);
        GetModuleFileNameA(self, path, MAX_PATH);
        if (char* slash = strrchr(path, '\\')) *slash = 0;
        dir = std::string(path) + "\\ep1-retraced";
        CreateDirectoryA(dir.c_str(), nullptr);
    }
    return dir.c_str();
}

const wchar_t* modDirW() {
    static std::wstring dir;
    if (dir.empty()) {
        wchar_t path[MAX_PATH];
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&modDirW), &self);
        GetModuleFileNameW(self, path, MAX_PATH);
        if (wchar_t* slash = wcsrchr(path, L'\\')) *slash = 0;
        dir = std::wstring(path) + L"\\ep1-retraced";
        CreateDirectoryW(dir.c_str(), nullptr);
    }
    return dir.c_str();
}

std::string tracerSetting(const char* key) {
    wchar_t path[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"EP1RETRACED_SETTINGS", path, MAX_PATH) || !path[0]) {
        wchar_t appData[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
        if (!n || n >= MAX_PATH) return {};
        _snwprintf(path, MAX_PATH - 1, L"%s\\EP1ReTraced\\settings.ini", appData);
    }
    const std::string k = key; // (ASCII)
    wchar_t value[256] = {};
    GetPrivateProfileStringW(L"in the game", std::wstring(k.begin(), k.end()).c_str(), L"", value, 256, path);
    char utf8[1024] = {};
    WideCharToMultiByte(CP_UTF8, 0, value, -1, utf8, sizeof(utf8), nullptr, nullptr);
    return utf8;
}

namespace {
FILE* g_log = nullptr;
std::mutex g_mutex;
const char* g_logName = "ddraw.log";

FILE* logFile() {
    if (!g_log) {
        const std::string name = g_logName; // (ASCII)
        g_log = _wfopen((std::wstring(modDirW()) + L"\\" + std::wstring(name.begin(), name.end())).c_str(), L"w");
    }
    return g_log;
}
} // namespace

// Another log than ddraw.log (a replay: the game's own stays as it is); before the first logf.
void logTo(const char* name) { g_logName = name; }

void logf(const char* fmt, ...) {
    std::lock_guard<std::mutex> lock(g_mutex);
    FILE* f = logFile();
    if (!f) return;
    va_list args;
    va_start(args, fmt);
    vfprintf(f, fmt, args);
    va_end(args);
    fflush(f);
}

HRESULT notImplemented(const char* what) {
    static std::set<std::string> seen;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!seen.insert(what).second) return E_NOTIMPL;
    }
    logf("NOT IMPLEMENTED: %s\n", what);
    return E_NOTIMPL;
}
