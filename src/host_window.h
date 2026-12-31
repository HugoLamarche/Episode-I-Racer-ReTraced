#pragma once

#include <atomic>
#include <thread>

// Inside the game, where EP1ReTraced shows the game's frames (for its frame generation): a window of
// EP1ReTraced's own inside the game's (a child window, as a browser's GPU process draws into the
// browser's), over the place the frame goes. It is disabled and never activated, so the mouse, the
// keys and the focus stay the game's; it moves, hides and goes with the game's window. It lives on a
// thread of its own that only answers its messages: a child of another process's window shares its
// input with it, and the game must never wait on EP1ReTraced's frames to have its messages answered.
class HostWindow {
public:
    // parent: the game's window (HWND). False: no window (EP1ReTraced then leaves the frames to the game).
    bool create(void* parent);
    void destroy();
    ~HostWindow() { destroy(); }
    void* hwnd() const { return hwnd_; }
    // Its place in the game's window (client pixels) and whether it shows; asked of its own thread
    // (never waited for).
    void place(int x, int y, int width, int height);
    void show(bool visible);
    bool visible() const { return visible_; }
    // Its size as it is now (client pixels).
    bool size(int& width, int& height) const;

private:
    void run(void* parent);
    std::thread thread_;
    void* hwnd_ = nullptr;
    std::atomic<bool> ready_{false};
    bool visible_ = false;
    int placed_[4] = {-1, -1, -1, -1};
};
