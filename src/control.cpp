#include "control.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace {

constexpr size_t LongestLine = 1 << 20; // (more without an end of line: not one of our tools)

std::string randomKey() {
    unsigned char bytes[32];
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return {};
    std::string text;
    for (const unsigned char b : bytes) {
        char two[3];
        std::snprintf(two, sizeof(two), "%02x", b);
        text += two;
    }
    return text;
}

// The key in a file only this user reads (their own local application data). Its path; empty: not written.
std::filesystem::path writeKey(const std::string& key, uint16_t port) {
    const wchar_t* base = _wgetenv(L"LOCALAPPDATA");
    if (key.empty() || !base || !*base) return {};
    std::error_code error;
    const std::filesystem::path dir = std::filesystem::path(base) / "EP1ReTraced";
    std::filesystem::create_directories(dir, error);
    const std::filesystem::path file = dir / ("control-" + std::to_string(port) + ".key");
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << key;
    out.close();
    return out ? file : std::filesystem::path();
}

bool same(const std::string& a, const std::string& b) { // (as long to compare wherever they differ)
    if (a.size() != b.size()) return false;
    unsigned char difference = 0;
    for (size_t i = 0; i < a.size(); ++i) difference |= static_cast<unsigned char>(a[i] ^ b[i]);
    return difference == 0;
}

} // namespace

bool ControlServer::start(uint16_t port) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    const BOOL alone = TRUE; // (no other program on the same port)
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&alone), sizeof(alone));
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_port = htons(port);
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // (this machine only)
    if (bind(s, reinterpret_cast<sockaddr*>(&at), sizeof(at)) != 0 || listen(s, 1) != 0) {
        closesocket(s);
        return false;
    }
    key_ = randomKey();
    keyFile_ = writeKey(key_, port);
    if (keyFile_.empty()) {
        std::printf("Control: could not write its key, not opened\n");
        closesocket(s);
        return false;
    }
    stopping_ = false;
    listener_ = uintptr_t(s);
    thread_ = std::thread([this] { serve(); });
    std::printf("Control: listening on 127.0.0.1:%u\n", unsigned(port));
    return true;
}

void ControlServer::stop() {
    if (!running()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    closesocket(SOCKET(listener_));
    if (client_ != ~uintptr_t(0)) closesocket(SOCKET(client_));
    if (thread_.joinable()) thread_.join();
    listener_ = client_ = ~uintptr_t(0);
    std::error_code error;
    std::filesystem::remove(keyFile_, error);
    WSACleanup();
}

void ControlServer::serve() {
    for (;;) {
        SOCKET c = accept(SOCKET(listener_), nullptr, nullptr);
        if (c == INVALID_SOCKET) return; // (stopped)
        client_ = uintptr_t(c);
        std::string pending;
        char buffer[4096];
        bool known = false, refused = false; // (its first line was the key; it was not)
        while (!refused) {
            const int got = recv(c, buffer, sizeof(buffer), 0);
            if (got <= 0) break;
            pending.append(buffer, size_t(got));
            for (size_t end; !refused && (end = pending.find('\n')) != std::string::npos;) {
                std::string line = pending.substr(0, end);
                pending.erase(0, end + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!known) {
                    known = same(line, "key " + key_);
                    refused = !known;
                    continue;
                }
                if (line.empty()) continue;
                std::lock_guard<std::mutex> lock(mutex_);
                commands_.push_back(line);
            }
            if (pending.size() > LongestLine) refused = true;
        }
        if (refused) std::printf("Control: a program without the key, refused\n");
        closesocket(c);
        client_ = ~uintptr_t(0);
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return;
    }
}

bool ControlServer::take(std::string& command) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (commands_.empty()) return false;
    command = commands_.front();
    commands_.pop_front();
    return true;
}

void ControlServer::reply(const std::string& text) {
    std::string line = text;
    for (char& ch : line)
        if (ch == '\n' || ch == '\r') ch = ' ';
    line += '\n';
    const SOCKET c = SOCKET(client_);
    if (c == INVALID_SOCKET) return;
    for (size_t sent = 0; sent < line.size();) {
        const int n = send(c, line.data() + sent, int(line.size() - sent), 0);
        if (n <= 0) return;
        sent += size_t(n);
    }
}
