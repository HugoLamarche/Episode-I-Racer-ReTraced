#include "host_window.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace {

constexpr wchar_t ClassName[] = L"EP1ReTracedHostWindow";

LRESULT CALLBACK hostProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    switch (message) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;          // (never takes the focus from the game)
    case WM_NCHITTEST: return HTTRANSPARENT;              // (the mouse is the game's)
    case WM_ERASEBKGND: return 1;                         // (the swapchain paints it)
    case WM_CLOSE: DestroyWindow(window); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    default: return DefWindowProcW(window, message, wp, lp);
    }
}

} // namespace

bool HostWindow::create(void* parent) {
    if (hwnd_ || !parent || !IsWindow(static_cast<HWND>(parent))) return false;
    thread_ = std::thread([this, parent] { run(parent); });
    // (made on its thread: waited for, at most 2 s)
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!ready_ && std::chrono::steady_clock::now() < until) Sleep(1);
    if (!hwnd_) {
        std::printf("Host window: could not be made in the game's window\n");
        if (thread_.joinable()) thread_.join();
        return false;
    }
    int width = 0, height = 0;
    size(width, height);
    MONITORINFO info{sizeof(info)};
    GetMonitorInfoW(MonitorFromWindow(static_cast<HWND>(parent), MONITOR_DEFAULTTONEAREST), &info);
    const int monitorWidth = info.rcMonitor.right - info.rcMonitor.left, monitorHeight = info.rcMonitor.bottom - info.rcMonitor.top;
    std::printf("Host window: %p in the game's window %p, %d x %d on a display of %d x %d\n", hwnd_, parent, width, height,
                monitorWidth, monitorHeight);
    // Much larger than the display: Windows enlarges it (the display's scale, the game not in real pixels). Its
    // images would fill the video memory: the game shows the pictures then.
    if (monitorWidth > 0 && monitorHeight > 0 && (width > monitorWidth * 5 / 4 || height > monitorHeight * 5 / 4)) {
        std::printf("Host window: not used, larger than the display (Windows' scaling): the game shows the pictures, without Frame Generation\n");
        destroy();
        return false;
    }
    return true;
}

void HostWindow::run(void* parent) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = hostProc;
    wc.hInstance = instance;
    wc.hCursor = nullptr; // (the game's cursor shows through)
    wc.lpszClassName = ClassName;
    RegisterClassExW(&wc);
    RECT client{};
    GetClientRect(static_cast<HWND>(parent), &client);
    // Disabled: input over it goes to the game's window under it; never activated.
    HWND window = CreateWindowExW(WS_EX_NOPARENTNOTIFY | WS_EX_NOACTIVATE, ClassName, L"EP1ReTraced",
                                  WS_CHILD | WS_DISABLED | WS_CLIPSIBLINGS, 0, 0, std::max<LONG>(client.right, 1),
                                  std::max<LONG>(client.bottom, 1), static_cast<HWND>(parent), nullptr, instance, nullptr);
    hwnd_ = window;
    ready_ = true;
    if (!window) return;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

void HostWindow::destroy() {
    if (hwnd_) PostMessageW(static_cast<HWND>(hwnd_), WM_CLOSE, 0, 0);
    if (thread_.joinable()) thread_.join();
    hwnd_ = nullptr;
    ready_ = false;
}

void HostWindow::place(int x, int y, int width, int height) {
    if (!hwnd_ || width <= 0 || height <= 0) return;
    if (placed_[0] == x && placed_[1] == y && placed_[2] == width && placed_[3] == height) return;
    placed_[0] = x, placed_[1] = y, placed_[2] = width, placed_[3] = height;
    SetWindowPos(static_cast<HWND>(hwnd_), HWND_TOP, x, y, width, height,
                 SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
}

void HostWindow::show(bool visible) {
    if (!hwnd_ || visible == visible_) return;
    visible_ = visible;
    SetWindowPos(static_cast<HWND>(hwnd_), HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
}

bool HostWindow::size(int& width, int& height) const {
    RECT r{};
    if (!hwnd_ || !GetClientRect(static_cast<HWND>(hwnd_), &r)) return false;
    width = r.right;
    height = r.bottom;
    return width > 0 && height > 0;
}
