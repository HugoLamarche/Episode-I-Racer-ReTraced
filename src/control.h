#pragma once

#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

// The control channel (--control <port>, off by default): one client at a time on 127.0.0.1, a command a line,
// each answered by one line. EP1ReTraced takes the commands on its own thread, one at a time (take, then reply when
// done: a command may take frames, a screenshot after the picture settles). tools/ep1retraced_mcp.py speaks it.
// Only for programs of this user: a client's first line must be "key <the key>", a random one made at each start
// and kept, while it runs, in %LOCALAPPDATA%\EP1ReTraced\control-<port>.key. Anything else (a web page's request
// to 127.0.0.1 too) is closed unread.
class ControlServer {
public:
    ~ControlServer() { stop(); }
    bool start(uint16_t port);
    void stop();
    bool running() const { return listener_ != ~uintptr_t(0); }
    // The next command waiting (false: none).
    bool take(std::string& command);
    // The answer to the command taken (one line: newlines in it are turned into spaces).
    void reply(const std::string& text);

private:
    void serve();
    std::string key_;
    std::filesystem::path keyFile_;
    uintptr_t listener_ = ~uintptr_t(0);
    uintptr_t client_ = ~uintptr_t(0);
    std::thread thread_;
    std::mutex mutex_;
    std::deque<std::string> commands_;
    bool stopping_ = false;
};
