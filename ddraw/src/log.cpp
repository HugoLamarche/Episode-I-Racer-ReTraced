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

namespace {

LPTOP_LEVEL_EXCEPTION_FILTER g_nextFilter = nullptr;

// "SWEP1RCR.EXE+0x86b1d": the file's name only, no path.
void place(const void* address, char* out, size_t size) {
    MEMORY_BASIC_INFORMATION m{};
    wchar_t path[MAX_PATH] = L"";
    if (VirtualQuery(address, &m, sizeof(m)) && m.Type == MEM_IMAGE && m.AllocationBase)
        GetModuleFileNameW(static_cast<HMODULE>(m.AllocationBase), path, MAX_PATH);
    const wchar_t* name = std::wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    if (*name) std::snprintf(out, size, "%ls+0x%zx", name, size_t(static_cast<const char*>(address) - static_cast<const char*>(m.AllocationBase)));
    else std::snprintf(out, size, "%p", address);
}

bool isCode(const void* address) {
    MEMORY_BASIC_INFORMATION m{};
    const DWORD run = PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return VirtualQuery(address, &m, sizeof(m)) && m.State == MEM_COMMIT && m.Type == MEM_IMAGE && (m.Protect & run) &&
           static_cast<const char*>(address) - static_cast<const char*>(m.BaseAddress) >= 6;
}

LONG WINAPI crashed(EXCEPTION_POINTERS* e) {
    static LONG once = 0;
    if (InterlockedExchange(&once, 1) == 0) {
        // Written on its own: the crash may have come while the log's lock was held.
        char text[2048];
        char where[320];
        place(e->ExceptionRecord->ExceptionAddress, where, sizeof(where));
        int n = std::snprintf(text, sizeof(text), "crash: the game crashed (%08lx) at %s", e->ExceptionRecord->ExceptionCode, where);
        if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->NumberParameters >= 2)
            n += std::snprintf(text + n, sizeof(text) - n, ", %s %p", e->ExceptionRecord->ExceptionInformation[0] == 1 ? "writing" : e->ExceptionRecord->ExceptionInformation[0] == 8 ? "running" : "reading",
                               reinterpret_cast<void*>(e->ExceptionRecord->ExceptionInformation[1]));
        n += std::snprintf(text + n, sizeof(text) - n, "\r\n");
        // What called it: the stack's values that point just after a call.
        const NT_TIB* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
        const DWORD* sp = reinterpret_cast<const DWORD*>(e->ContextRecord->Esp & ~3u);
        const DWORD* end = static_cast<const DWORD*>(tib->StackBase);
        if (sp >= tib->StackLimit && sp < end) {
            int found = 0;
            for (int i = 0; i < 2048 && sp + i < end && found < 12 && n < int(sizeof(text)) - 340; ++i) {
                const BYTE* p = reinterpret_cast<const BYTE*>(sp[i]);
                if (!isCode(p) || !(p[-5] == 0xe8 || p[-2] == 0xff || p[-3] == 0xff || p[-6] == 0xff)) continue;
                place(p, where, sizeof(where));
                n += std::snprintf(text + n, sizeof(text) - n, "crash:   from %s\r\n", where);
                ++found;
            }
        }
        const std::string name = g_logName;
        const HANDLE f = CreateFileW((std::wstring(modDirW()) + L"\\" + std::wstring(name.begin(), name.end())).c_str(), FILE_APPEND_DATA,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(f, text, DWORD(n), &written, nullptr);
            CloseHandle(f);
        }
    }
    return g_nextFilter ? g_nextFilter(e) : EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void watchCrashes() {
    const LPTOP_LEVEL_EXCEPTION_FILTER before = SetUnhandledExceptionFilter(crashed);
    if (before != crashed) g_nextFilter = before;
}
