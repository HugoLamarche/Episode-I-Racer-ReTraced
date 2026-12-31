#include "speed.h"

#include <windows.h>

void keepFullSpeed() {
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    state.StateMask = 0; // off for both
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
    // The foreground program gets the GPU first: inside the game that is the game, whose own
    // picture nobody sees. EP1ReTraced asks for a high GPU scheduling class (gdi32's
    // D3DKMTSetProcessSchedulingPriorityClass; 4 = high) and a little more CPU.
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    using SetGpuPriority = LONG(WINAPI*)(HANDLE, int);
    if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll")) {
        auto set = reinterpret_cast<SetGpuPriority>(GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass"));
        if (set) set(GetCurrentProcess(), 4);
    }
}
