#include "win_util.h"

#ifdef _WIN32
#include <windows.h>

#include <chrono>
#include <thread>

void armExitWatchdog(unsigned seconds) {
    std::thread([seconds] {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        // (written straight to the log's handle: the C runtime's stdout may be held by the thread that hangs)
        static const char line[] = "EP1ReTraced exit: stuck (the step above), ended\n";
        DWORD written = 0;
        WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, DWORD(sizeof(line) - 1), &written, nullptr);
        TerminateProcess(GetCurrentProcess(), 3);
    }).detach();
}

std::string monitorDeviceName(void* monitor) {
    MONITORINFOEXA info{};
    info.cbSize = sizeof(info);
    if (!monitor || !GetMonitorInfoA(static_cast<HMONITOR>(monitor), &info)) return {};
    return info.szDevice;
}

#else

void armExitWatchdog(unsigned) {}
std::string monitorDeviceName(void*) { return {}; }

#endif
