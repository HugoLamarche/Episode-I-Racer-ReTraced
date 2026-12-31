#include "movie.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>

namespace {

float smoothed(float x) {
    x = std::clamp(x, 0.0f, 1.0f);
    return x * x * x * (x * (6.0f * x - 15.0f) + 10.0f);
}

// ---------------------------------------------------------------- the DLL's player, through a pipe
// Only listens: the tool that wrote the script waits for the pipe and starts the player, which sends its frames
// (nothing is started from here). Of this computer only, and never one another program already made.
// Reads its frames on a thread of its own, a few ahead.
class Player {
public:
    Player(const std::string& name, uint32_t width, uint32_t height) : bytes_(size_t(width) * height * 4) {
        pipe_ = CreateNamedPipeA(("\\\\.\\pipe\\ep1retraced_movie_" + name).c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                 PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 1 << 20, 1 << 25, 0, nullptr);
        stop_ = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        if (pipe_ == INVALID_HANDLE_VALUE) {
            ended_ = true;
            return;
        }
        thread_ = std::thread([this] { read(); });
    }
    ~Player() {
        SetEvent(stop_);
        {
            std::lock_guard lock(mutex_);
            discard_ = true;
        }
        room_.notify_all();
        if (thread_.joinable()) thread_.join();
        if (pipe_ != INVALID_HANDLE_VALUE) CloseHandle(pipe_);
        CloseHandle(stop_);
    }
    // The player's frame n (never going back): 1 there, 0 not yet, -1 it ended before.
    int frame(int n, const uint8_t*& data) {
        std::lock_guard lock(mutex_);
        while (at_ < n && !waiting_.empty()) {
            now_ = std::move(waiting_.front());
            waiting_.pop_front();
            ++at_;
            room_.notify_all();
        }
        data = now_.data();
        return at_ == n ? 1 : ended_ ? -1 : 0;
    }

private:
    bool wait(OVERLAPPED& o, DWORD& got) { // (false: the player closed the pipe, or it is stopped)
        const HANDLE any[2] = {o.hEvent, stop_};
        const DWORD which = WaitForMultipleObjects(2, any, FALSE, INFINITE);
        if (which != WAIT_OBJECT_0) {
            CancelIo(pipe_);
            GetOverlappedResult(pipe_, &o, &got, TRUE);
            return false;
        }
        return GetOverlappedResult(pipe_, &o, &got, FALSE) != 0;
    }
    void read() {
        OVERLAPPED o{};
        o.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        DWORD got = 0;
        bool ok = ConnectNamedPipe(pipe_, &o) || GetLastError() == ERROR_PIPE_CONNECTED || (GetLastError() == ERROR_IO_PENDING && wait(o, got));
        while (ok) {
            std::vector<uint8_t> frame(bytes_);
            for (size_t done = 0; ok && done < bytes_; done += got) {
                ResetEvent(o.hEvent);
                got = 0;
                const DWORD piece = DWORD(std::min<size_t>(bytes_ - done, 1 << 20));
                if (ReadFile(pipe_, frame.data() + done, piece, nullptr, &o) || GetLastError() == ERROR_IO_PENDING) ok = wait(o, got) && got > 0;
                else ok = false;
            }
            if (!ok) break;
            std::unique_lock lock(mutex_);
            room_.wait(lock, [&] { return waiting_.size() < 4 || discard_; });
            if (discard_) break;
            waiting_.push_back(std::move(frame));
        }
        CloseHandle(o.hEvent);
        std::lock_guard lock(mutex_);
        ended_ = true;
    }

    size_t bytes_;
    HANDLE pipe_ = INVALID_HANDLE_VALUE, stop_ = nullptr;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable room_;
    std::deque<std::vector<uint8_t>> waiting_;
    std::vector<uint8_t> now_;
    int at_ = -1;
    bool ended_ = false, discard_ = false;
};

// ---------------------------------------------------------------- the titles
struct Coverage { // 0..1
    int w = 0, h = 0;
    std::vector<float> a;
    float at(int x, int y) const { return x < 0 || y < 0 || x >= w || y >= h ? 0.0f : a[size_t(y) * w + x]; }
};

std::wstring wide(const std::string& s) {
    std::wstring w(size_t(MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), int(w.size()));
    return w;
}

// A line of text, drawn by Windows four times as large and brought down: its box is the font's (ascent to descent).
Coverage drawLine(const std::string& text, std::initializer_list<const wchar_t*> faces, float em, float spacing) {
    constexpr int Scale = 4;
    const std::wstring w = wide(text);
    HDC dc = CreateCompatibleDC(nullptr);
    LOGFONTW font{};
    font.lfHeight = -int(std::lround(em * Scale));
    font.lfCharSet = DEFAULT_CHARSET;
    font.lfQuality = ANTIALIASED_QUALITY;
    HFONT made = nullptr;
    for (const wchar_t* face : faces) {
        wcsncpy_s(font.lfFaceName, face, _TRUNCATE);
        made = CreateFontIndirectW(&font);
        SelectObject(dc, made);
        wchar_t got[LF_FACESIZE]{};
        GetTextFaceW(dc, LF_FACESIZE, got);
        if (_wcsicmp(got, font.lfFaceName) == 0) break;
        SelectObject(dc, GetStockObject(SYSTEM_FONT));
        DeleteObject(made);
        made = nullptr;
    }
    if (!made) {
        wcscpy_s(font.lfFaceName, L"Segoe UI");
        made = CreateFontIndirectW(&font);
        SelectObject(dc, made);
    }
    SetTextCharacterExtra(dc, int(std::lround(spacing * Scale)));
    SIZE size{};
    GetTextExtentPoint32W(dc, w.c_str(), int(w.size()), &size);
    TEXTMETRICW metric{};
    GetTextMetricsW(dc, &metric);
    Coverage out;
    out.w = std::max(int(size.cx + Scale - 1) / Scale, 1) + 4; // (two pixels either side: what leans out)
    out.h = std::max(int(metric.tmHeight + Scale - 1) / Scale, 1);
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), out.w * Scale, -out.h * Scale, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    SelectObject(dc, bitmap);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    TextOutW(dc, 2 * Scale, 0, w.c_str(), int(w.size()));
    GdiFlush();
    const uint32_t* p = static_cast<const uint32_t*>(bits);
    out.a.assign(size_t(out.w) * out.h, 0.0f);
    for (int y = 0; y < out.h * Scale; ++y)
        for (int x = 0; x < out.w * Scale; ++x)
            out.a[size_t(y / Scale) * out.w + x / Scale] += float(p[size_t(y) * out.w * Scale + x] >> 8 & 255) / (255.0f * Scale * Scale);
    DeleteDC(dc);
    DeleteObject(bitmap);
    DeleteObject(made);
    return out;
}

Coverage blurred(const Coverage& in, float sigma) {
    const int r = std::max(int(std::ceil(sigma * 3.0f)), 1);
    std::vector<float> weight(size_t(r) * 2 + 1);
    float sum = 0.0f;
    for (int i = -r; i <= r; ++i) sum += weight[size_t(i + r)] = std::exp(-0.5f * float(i * i) / (sigma * sigma));
    Coverage a = in, b = in;
    for (int y = 0; y < in.h; ++y)
        for (int x = 0; x < in.w; ++x) {
            float v = 0.0f;
            for (int i = std::max(-r, -x); i <= std::min(r, in.w - 1 - x); ++i) v += in.a[size_t(y) * in.w + x + i] * weight[size_t(i + r)];
            a.a[size_t(y) * in.w + x] = v / sum;
        }
    for (int y = 0; y < in.h; ++y)
        for (int i = std::max(-r, -y); i <= std::min(r, in.h - 1 - y); ++i) {
            const float k = weight[size_t(i + r)] / sum;
            const float* from = &a.a[size_t(y + i) * in.w];
            float* to = &b.a[size_t(y) * in.w];
            if (i == std::max(-r, -y)) std::fill(to, to + in.w, 0.0f);
            for (int x = 0; x < in.w; ++x) to[x] += from[x] * k;
        }
    return b;
}

struct Sprite {
    int x = 0, y = 0, w = 0, h = 0;
    std::vector<float> rgba; // (sRGB, its alpha beside it)
    Image image;
    VkDescriptorSet set = VK_NULL_HANDLE;
};

struct Text {
    int first = 0, frames = 0, fade = 1;
    Sprite sprite;
};

std::vector<std::string> split(const std::string& s, char by) {
    std::vector<std::string> out{""};
    for (char c : s) {
        if (c == by) out.emplace_back();
        else out.back() += c;
    }
    return out;
}

// A title (sizes in hundredths of the video's height): the text, smaller lines under it, a soft shadow.
Sprite drawTitle(const std::string& text, const std::string& small, const std::string& place, float size, bool card, int width, int height) {
    const float rem = float(height) / 100.0f;
    const float big = (card ? 8.0f : 7.0f) * size * rem, little = (card ? 4.0f : 4.3f) * size * rem;
    struct Line {
        Coverage c;
        float top;
        float colour[3];
    };
    std::vector<Line> lines;
    float y = 0.0f;
    auto add = [&](const Coverage& c, float box, float r, float g, float b) {
        lines.push_back({c, y + (box - float(c.h)) * 0.5f, {r, g, b}});
        y += box;
    };
    if (!text.empty())
        for (const std::string& l : split(text, '\n'))
            add(drawLine(l, {L"Bahnschrift SemiBold SemiCondensed", L"Bahnschrift SemiBold", L"Segoe UI Semibold"}, big, big * 0.01f), big * 1.1f, 1, 1, 1);
    if (!small.empty()) {
        y += (card ? 1.8f : 1.1f) * rem;
        for (const std::string& l : split(small, '\n')) {
            const Coverage c = drawLine(l, {L"Bahnschrift SemiLight", L"Bahnschrift", L"Segoe UI"}, little, 0.0f);
            if (card) add(c, little * 1.35f, 0.788f, 0.808f, 0.839f);
            else add(c, little * 1.35f, 1, 1, 1);
        }
    }
    const float top = place == "bottom" ? 88.0f * rem - y : place == "top" ? 12.0f * rem : place == "centre" ? (float(height) - y) * 0.5f : 29.0f * rem;
    const int margin = card ? 2 : int(std::ceil(4.0f * rem));
    Sprite s;
    int widest = 0;
    for (const Line& l : lines) widest = std::max(widest, l.c.w);
    s.w = widest + 2 * margin;
    s.h = int(std::ceil(y)) + 2 * margin;
    s.x = (width - s.w) / 2;
    s.y = int(std::lround(top)) - margin;
    Coverage all{s.w, s.h, std::vector<float>(size_t(s.w) * s.h, 0.0f)};
    std::vector<float> colour(size_t(s.w) * s.h * 3, 1.0f);
    for (const Line& l : lines) {
        const int x0 = (s.w - l.c.w) / 2, y0 = margin + int(std::lround(l.top));
        for (int j = 0; j < l.c.h; ++j)
            for (int i = 0; i < l.c.w; ++i) {
                const int px = x0 + i, py = y0 + j;
                if (px < 0 || py < 0 || px >= s.w || py >= s.h || l.c.at(i, j) <= 0.0f) continue;
                const size_t at = size_t(py) * s.w + px;
                all.a[at] = std::max(all.a[at], l.c.at(i, j));
                std::copy(l.colour, l.colour + 3, &colour[at * 3]);
            }
    }
    Coverage tight = all, soft = all;
    if (!card) {
        tight = blurred(all, 0.25f * rem);
        soft = blurred(all, 1.2f * rem);
    }
    const int down = int(std::lround(0.2f * rem));
    s.rgba.resize(size_t(s.w) * s.h * 4);
    for (int j = 0; j < s.h; ++j)
        for (int i = 0; i < s.w; ++i) {
            const size_t at = size_t(j) * s.w + i;
            const float t = std::min(all.a[at], 1.0f);
            const float shade = card ? 0.0f : 1.0f - (1.0f - tight.a[at] * 0.55f) * (1.0f - soft.at(i, j - down) * 0.75f);
            const float a = 1.0f - (1.0f - t) * (1.0f - shade);
            for (int c = 0; c < 3; ++c) s.rgba[at * 4 + c] = a > 0.0f ? colour[at * 3 + c] * t / a : 0.0f;
            s.rgba[at * 4 + 3] = a;
        }
    return s;
}

// "Original", "Path traced": on a dark plate, in the corner of its side.
Sprite drawLabel(const std::string& text, bool left, int width, int height) {
    const float rem = float(height) / 100.0f;
    const Coverage c = drawLine(text, {L"Bahnschrift", L"Segoe UI"}, 2.8f * rem, 0.0f);
    const int padX = int(1.5f * rem), padTop = int(0.7f * rem), padBottom = int(0.8f * rem);
    const float radius = 0.5f * rem;
    Sprite s;
    s.w = c.w + 2 * padX;
    s.h = c.h + padTop + padBottom;
    s.x = left ? int(5.0f * rem) : width - int(5.0f * rem) - s.w;
    s.y = int(5.0f * rem);
    s.rgba.resize(size_t(s.w) * s.h * 4);
    for (int j = 0; j < s.h; ++j)
        for (int i = 0; i < s.w; ++i) {
            const float dx = std::max({radius - (i + 0.5f), i + 0.5f - (s.w - radius), 0.0f});
            const float dy = std::max({radius - (j + 0.5f), j + 0.5f - (s.h - radius), 0.0f});
            const float plate = 0.6f * std::clamp(radius - std::sqrt(dx * dx + dy * dy) + 0.5f, 0.0f, 1.0f);
            const float t = std::min(c.at(i - padX, j - padTop), 1.0f), a = 1.0f - (1.0f - t) * (1.0f - plate);
            const float dark[3] = {8 / 255.0f, 10 / 255.0f, 14 / 255.0f};
            float* p = &s.rgba[(size_t(j) * s.w + i) * 4];
            for (int k = 0; k < 3; ++k) p[k] = a > 0.0f ? (t + dark[k] * plate * (1.0f - t)) / a : 0.0f;
            p[3] = a;
        }
    return s;
}

struct Push {
    int32_t x0, y0, x1, y1;
    float colour[4];
    float amount;
    int32_t op, cut;
    uint32_t hdr;
    float paperWhite;
    int32_t spriteX, spriteY;
    float soft;
};

enum { Sides, DrawSprite, Fill, Mix, Show, Take };

} // namespace

struct Movie::Impl {
    enum class Enter { Cut, Fade, Flash, Dissolve, Wipe };
    struct Side {
        bool used = false;
        uint32_t w = 0, h = 0;
        std::string pipe;
        std::vector<int> use;
    };
    struct Shot {
        std::string name;
        enum class Kind { Capture, Track, Card } kind = Kind::Capture;
        int track = -1, pod = -1, frames = 0, preroll = 60;
        std::vector<std::array<float, 7>> camera;
        Enter enter = Enter::Cut;
        int enterFrames = 0, leaveFrames = 0;
        int tail = 0; // its last frames, shown under the next one's dissolve
        Side sides[2]; // after (path traced), before
        std::vector<std::pair<float, float>> wipe;
        bool afterLeft = true;
        float enterWay[3] = {1.0f, 0.0f, 0.15f}, soft[3] = {0.0f, 1.0f, 0.0f};
        std::vector<std::pair<int, std::string>> commands;
        bool menu = false;
    };

    Gpu* gpu = nullptr;
    std::vector<Shot> shots;
    std::vector<Text> titles;
    Sprite labels[2];
    bool labelled = false;
    Recorder::Settings recording;
    std::filesystem::path out;
    Image picture, shown; // (the renderer's)
    float paperWhite = 200.0f;
    std::string failed;

    size_t now = 0;       // the shot
    int frame = 0;        // of it (below 0: settling)
    int made = 0;         // the video's frames so far
    int loadedTrack = -2, loadedPod = -2;
    size_t commanded = 0; // of the shot's
    bool begun = false, ready = false;
    uint64_t waitingSince = 0, startedAt = 0;
    std::unique_ptr<Player> players[2];
    std::vector<std::unique_ptr<Player>> finished;

    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    Image none, sidePictures[2];
    VkDescriptorSet noneSet = VK_NULL_HANDLE, sideSet = VK_NULL_HANDLE;
    std::vector<std::pair<Image, VkDescriptorSet>> held;
    std::pair<Image, VkDescriptorSet> last{}; // the video's last frame: in the window while the next is waited for

    const Shot& shot() const { return shots[now]; }

    bool read(const std::filesystem::path& script, std::string& error);
    bool createPipeline(const std::string& shaderDir);
    VkDescriptorSet makeSet(const Image& a, const Image& b);
    void upload(const Image& to, const void* data, VkDeviceSize bytes);
    void makeSprite(Sprite& s);
    void draw(VkCommandBuffer cmd, VkDescriptorSet set, Push push);
    void destroy();
    float share(int f) const {
        const auto& w = shot().wipe;
        if (w.empty()) return shot().sides[0].used ? 1.0f : 0.0f;
        if (float(f) <= w.front().first) return w.front().second;
        for (size_t i = 1; i < w.size(); ++i)
            if (float(f) < w[i].first)
                return w[i - 1].second + (w[i].second - w[i - 1].second) * smoothed((float(f) - w[i - 1].first) / std::max(w[i].first - w[i - 1].first, 1e-3f));
        return w.back().second;
    }
};

Movie::Movie() = default;
Movie::~Movie() = default;

bool Movie::Impl::read(const std::filesystem::path& script, std::string& error) {
    std::ifstream file(script);
    if (!file) return error = "cannot read " + script.string(), false;
    auto unescaped = [](std::string s) {
        for (size_t at; (at = s.find("\\n")) != std::string::npos;) s.replace(at, 2, "\n");
        return s;
    };
    const int w = int(picture.extent.width), h = int(picture.extent.height);
    for (std::string line; std::getline(file, line);) {
        std::istringstream in(line);
        std::string key, word;
        if (!(in >> key)) continue;
        if (key == "shot") {
            shots.emplace_back();
            in >> shots.back().name;
            continue;
        }
        if (key == "codec") {
            in >> word;
            recording.codec = word == "h264" ? VideoCodec::H264 : VideoCodec::H265;
        } else if (key == "qp") {
            in >> recording.qp;
        } else if (key == "height") {
            in >> recording.height;
        } else if (key == "fps") {
            in >> recording.fps;
        } else if (key == "title") {
            const std::vector<std::string> part = split(line, '\t');
            std::istringstream first(part[0]);
            Text t;
            std::string place, kind;
            float size = 1.0f;
            first >> word >> t.first >> t.frames >> t.fade >> place >> size >> kind;
            if (part.size() < 3) return error = "a title without its text", false;
            t.sprite = drawTitle(unescaped(part[1]), unescaped(part[2]), place, size, kind == "card", w, h);
            titles.push_back(std::move(t));
        } else if (key == "label") {
            const std::vector<std::string> part = split(line, '\t');
            const bool before = part[0].find("before") != std::string::npos;
            if (part.size() > 1) labels[before] = drawLabel(part[1], !before, w, h), labelled = true;
        } else if (shots.empty()) {
            return error = "what is \"" + key + "\"?", false;
        } else {
            Shot& s = shots.back();
            if (key == "track") {
                s.kind = Shot::Kind::Track;
                in >> s.track >> s.pod;
            } else if (key == "card") {
                s.kind = Shot::Kind::Card;
            } else if (key == "frames") {
                in >> s.frames;
            } else if (key == "preroll") {
                in >> s.preroll;
            } else if (key == "c") {
                std::array<float, 7> c{};
                for (float& x : c) in >> x;
                s.camera.push_back(c);
            } else if (key == "enter") {
                in >> word >> s.enterFrames;
                s.enter = word == "fade" ? Enter::Fade : word == "flash" ? Enter::Flash : word == "dissolve" ? Enter::Dissolve : word == "wipe" ? Enter::Wipe : Enter::Cut;
                if ((s.enter == Enter::Dissolve || s.enter == Enter::Wipe) && shots.size() > 1) shots[shots.size() - 2].tail = s.enterFrames;
            } else if (key == "enterway") {
                in >> s.enterWay[0] >> s.enterWay[1] >> s.enterWay[2];
            } else if (key == "soft") {
                in >> s.soft[0] >> s.soft[1] >> s.soft[2];
            } else if (key == "do") {
                int at = 0;
                in >> at >> std::ws;
                std::string what;
                std::getline(in, what);
                s.commands.emplace_back(at, what);
            } else if (key == "menu") {
                s.menu = true;
            } else if (key == "leave") {
                in >> word >> s.leaveFrames;
                if (word != "fade") s.leaveFrames = 0;
            } else if (key == "side") {
                in >> word;
                Side& side = s.sides[word == "before"];
                in >> side.w >> side.h >> side.pipe;
                if (side.pipe.empty() || side.pipe.size() > 64 || !std::all_of(side.pipe.begin(), side.pipe.end(), [](unsigned char c) { return c < 128 && std::isalnum(c); }))
                    return error = "a side's name is letters and digits", false;
                side.used = true;
            } else if (key == "use") {
                in >> word;
                for (int n; in >> n;) s.sides[word == "before"].use.push_back(n);
            } else if (key == "wipe") {
                float t = 0, v = 0;
                in >> t >> v;
                s.wipe.emplace_back(t, v);
            } else if (key == "afterleft") {
                in >> s.afterLeft;
            } else {
                return error = "what is \"" + key + "\"?", false;
            }
        }
    }
    if (shots.empty()) return error = "no shots", false;
    for (const Shot& s : shots) {
        bool ok = s.frames > 0 && s.tail < s.frames && s.tail <= 120;
        if (s.kind == Shot::Kind::Track) ok = ok && int(s.camera.size()) == s.frames;
        if (s.kind == Shot::Kind::Capture) {
            ok = ok && (s.sides[0].used || s.sides[1].used);
            for (const Side& side : s.sides) ok = ok && (!side.used || (int(side.use.size()) == s.frames && side.w && side.h && side.w <= 16384 && side.h <= 16384 && *std::min_element(side.use.begin(), side.use.end()) >= 0));
        }
        if (!ok) return error = "the shot " + s.name + " is not whole", false;
    }
    return true;
}

bool Movie::Impl::createPipeline(const std::string& shaderDir) {
    std::ifstream file(shaderDir + "/movie.spv", std::ios::binary | std::ios::ate);
    if (!file) return false;
    std::vector<uint32_t> code((size_t(file.tellg()) + 3) / 4);
    const std::streamsize size = std::streamsize(file.tellg());
    file.seekg(0);
    file.read(reinterpret_cast<char*>(code.data()), size);
    const VkDevice device = gpu->device;
    VkDescriptorSetLayoutBinding bindings[4]{};
    for (uint32_t i = 0; i < 4; ++i) {
        const bool sampled = i == 1 || i == 2;
        bindings[i] = {i, sampled ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = 4;
    layoutInfo.pBindings = bindings;
    VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &setLayout));
    VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &setLayout;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &push;
    VK_CHECK(vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout));
    VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    moduleInfo.codeSize = size_t(size);
    moduleInfo.pCode = code.data();
    VkShaderModule module = VK_NULL_HANDLE;
    VK_CHECK(vkCreateShaderModule(device, &moduleInfo, nullptr, &module));
    VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    info.stage.module = module;
    info.stage.pName = "main";
    info.layout = pipelineLayout;
    const bool ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) == VK_SUCCESS;
    vkDestroyShaderModule(device, module, nullptr);
    constexpr uint32_t Sets = 512;
    const VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * Sets}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2 * Sets}};
    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    poolInfo.maxSets = Sets;
    poolInfo.poolSizeCount = 2;
    poolInfo.pPoolSizes = sizes;
    VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool));
    return ok;
}

VkDescriptorSet Movie::Impl::makeSet(const Image& a, const Image& b) {
    VkDescriptorSetAllocateInfo allocInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocInfo.descriptorPool = pool;
    allocInfo.descriptorSetCount = 1;
    allocInfo.pSetLayouts = &setLayout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VK_CHECK(vkAllocateDescriptorSets(gpu->device, &allocInfo, &set));
    const VkDescriptorImageInfo images[4] = {{VK_NULL_HANDLE, picture.view, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, a.view, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, b.view, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, shown.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[4]{};
    for (uint32_t i = 0; i < 4; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = i == 1 || i == 2 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[i].pImageInfo = &images[i];
    }
    vkUpdateDescriptorSets(gpu->device, 4, writes, 0, nullptr);
    return set;
}

void Movie::Impl::upload(const Image& to, const void* data, VkDeviceSize bytes) {
    vkQueueWaitIdle(gpu->queue); // (a frame before may still read it)
    Buffer staging = gpu->createHostBufferWithData(data, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    gpu->immediateSubmit([&](VkCommandBuffer cmd) {
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {to.extent.width, to.extent.height, 1};
        vkCmdCopyBufferToImage(cmd, staging.buffer, to.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    });
    gpu->destroyBuffer(staging);
}

void Movie::Impl::makeSprite(Sprite& s) {
    if (s.rgba.empty()) return;
    s.image = gpu->createImage(VK_FORMAT_R32G32B32A32_SFLOAT, {uint32_t(s.w), uint32_t(s.h)}, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    upload(s.image, s.rgba.data(), s.rgba.size() * sizeof(float));
    s.rgba = {};
    s.set = makeSet(s.image, none);
}

void Movie::Impl::draw(VkCommandBuffer cmd, VkDescriptorSet set, Push push) {
    const int w = int(picture.extent.width), h = int(picture.extent.height);
    push.x0 = std::max(push.x0, 0);
    push.y0 = std::max(push.y0, 0);
    push.x1 = std::min(push.x1, w);
    push.y1 = std::min(push.y1, h);
    if (push.x0 >= push.x1 || push.y0 >= push.y1) return;
    push.hdr = gpu->hdrActive;
    push.paperWhite = paperWhite;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, uint32_t(push.x1 - push.x0 + 7) / 8, uint32_t(push.y1 - push.y0 + 7) / 8, 1);
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                      VK_ACCESS_2_TRANSFER_READ_BIT);
}

void Movie::Impl::destroy() {
    for (auto& p : players) p.reset();
    finished.clear();
    if (!gpu) return;
    vkDeviceWaitIdle(gpu->device);
    for (Text& t : titles)
        if (t.sprite.image.image) gpu->destroyImage(t.sprite.image);
    for (Sprite& s : labels)
        if (s.image.image) gpu->destroyImage(s.image);
    for (Image& i : sidePictures)
        if (i.image) gpu->destroyImage(i);
    for (auto& h : held) gpu->destroyImage(h.first);
    if (last.first.image) gpu->destroyImage(last.first);
    if (none.image) gpu->destroyImage(none);
    if (pool) vkDestroyDescriptorPool(gpu->device, pool, nullptr);
    if (pipeline) vkDestroyPipeline(gpu->device, pipeline, nullptr);
    if (pipelineLayout) vkDestroyPipelineLayout(gpu->device, pipelineLayout, nullptr);
    if (setLayout) vkDestroyDescriptorSetLayout(gpu->device, setLayout, nullptr);
    gpu = nullptr;
}

bool Movie::start(Gpu& gpu, const std::string& shaderDir, const std::filesystem::path& script, const std::filesystem::path& out,
                  const Image& picture, const Image& shown, float paperWhite, std::string& error) {
    d_ = std::make_unique<Impl>();
    Impl& d = *d_;
    d.gpu = &gpu;
    d.picture = picture;
    d.shown = shown;
    d.paperWhite = paperWhite;
    d.out = out;
    d.recording.rate = VideoEncoder::Config::Rate::ConstantQp;
    d.recording.qp = 16;
    if (!d.read(script, error) || (!d.createPipeline(shaderDir) && (error = "its shader is missing", true))) {
        d.destroy();
        d_.reset();
        return false;
    }
    d.none = gpu.createImage(VK_FORMAT_R8G8B8A8_UNORM, {1, 1}, VK_IMAGE_USAGE_SAMPLED_BIT);
    d.noneSet = d.makeSet(d.none, d.none);
    for (Text& t : d.titles) d.makeSprite(t.sprite);
    for (Sprite& s : d.labels) d.makeSprite(s);
    d.startedAt = GetTickCount64();
    fps_ = float(d.recording.fps);
    active_ = true;
    return true;
}

bool Movie::wantsTrack(int& model, int& pod) const {
    if (!active_ || d_->begun || d_->shot().kind != Impl::Shot::Kind::Track) return false;
    model = d_->shot().track;
    pod = d_->shot().pod;
    return model != d_->loadedTrack || pod != d_->loadedPod;
}

void Movie::trackLoaded() {
    d_->loadedTrack = d_->shot().track;
    d_->loadedPod = d_->shot().pod;
}

bool Movie::command(std::string& command) {
    if (!active_) return false;
    Impl& d = *d_;
    const Impl::Shot& s = d.shot();
    int model = -1, pod = -1;
    if (wantsTrack(model, pod) || d.commanded >= s.commands.size()) return false;
    if (s.commands[d.commanded].first > (d.begun ? std::max(d.frame, 0) : 0)) return false;
    command = s.commands[d.commanded++].second;
    return true;
}

const std::array<float, 7>* Movie::camera() const {
    if (!active_ || d_->shot().kind != Impl::Shot::Kind::Track) return nullptr;
    return &d_->shot().camera[size_t(d_->begun ? std::max(d_->frame, 0) : 0)];
}

void Movie::prepare() {
    Impl& d = *d_;
    const Impl::Shot& s = d.shot();
    int model = -1, pod = -1;
    if (wantsTrack(model, pod)) { // (not loaded yet: this frame is none of its)
        d.ready = false;
        d.frame = 0;
        return;
    }
    if (!d.begun) {
        d.begun = true;
        d.frame = s.kind == Impl::Shot::Kind::Track ? -s.preroll : 0;
        d.waitingSince = GetTickCount64();
        if (s.kind == Impl::Shot::Kind::Capture) {
            vkQueueWaitIdle(d.gpu->queue);
            const VkFormat format = d.gpu->hdrActive ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM;
            for (int i = 0; i < 2; ++i) {
                if (d.sidePictures[i].image) d.gpu->destroyImage(d.sidePictures[i]);
                d.sidePictures[i] = {};
                if (!s.sides[i].used) continue;
                d.sidePictures[i] = d.gpu->createImage(format, {s.sides[i].w, s.sides[i].h}, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
                d.players[i] = std::make_unique<Player>(s.sides[i].pipe, s.sides[i].w, s.sides[i].h);
            }
            // (gA is what is on the left)
            const Image* after = s.sides[0].used ? &d.sidePictures[0] : &d.sidePictures[1];
            const Image* before = s.sides[1].used ? &d.sidePictures[1] : &d.sidePictures[0];
            d.sideSet = s.afterLeft ? d.makeSet(*after, *before) : d.makeSet(*before, *after);
        }
    }
    d.ready = d.frame >= 0;
    if (s.kind != Impl::Shot::Kind::Capture) return;
    const uint8_t* data[2] = {};
    // (waited for here a while: a frame drawn meanwhile is one the player's EP1ReTraced has the graphics card without)
    for (int tries = 0; tries < 20 && d.failed.empty(); ++tries) {
        if (tries) Sleep(5);
        d.ready = true;
        for (int i = 0; i < 2 && d.failed.empty(); ++i) {
            if (!s.sides[i].used) continue;
            const int got = d.players[i]->frame(s.sides[i].use[size_t(d.frame)], data[i]);
            if (got < 0) d.failed = "the player ended before " + s.name + "'s frame " + std::to_string(d.frame) + (i ? " (before)" : " (after)");
            if (got <= 0) d.ready = false;
        }
        if (d.ready) break;
    }
    if (!d.ready) {
        if (GetTickCount64() - d.waitingSince > 180000) d.failed = "the player stopped answering at " + s.name;
        return;
    }
    d.waitingSince = GetTickCount64();
    for (int i = 0; i < 2; ++i)
        if (data[i]) d.upload(d.sidePictures[i], data[i], VkDeviceSize(s.sides[i].w) * s.sides[i].h * 4);
}

void Movie::compose(VkCommandBuffer cmd) {
    if (!active_) return;
    Impl& d = *d_;
    const Impl::Shot& s = d.shot();
    const int w = int(d.picture.extent.width), h = int(d.picture.extent.height), f = d.frame;
    memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    Push whole{0, 0, w, h};
    auto showLast = [&] {
        if (!d.last.second) return;
        Push p = whole;
        p.op = Mix;
        p.amount = 0.0f;
        d.draw(cmd, d.last.second, p);
        p = whole;
        p.op = Show;
        d.draw(cmd, d.noneSet, p);
    };
    auto keep = [&](const Image& image) {
        VkImageCopy copy{};
        copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.extent = {uint32_t(w), uint32_t(h), 1};
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                      VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        vkCmdCopyImage(cmd, d.picture.image, VK_IMAGE_LAYOUT_GENERAL, image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        memoryBarrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                      VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };
    auto makeKept = [&] {
        Image image = d.gpu->createImage(VK_FORMAT_R16G16B16A16_SFLOAT, d.picture.extent, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        return std::pair<Image, VkDescriptorSet>(image, d.makeSet(image, d.none));
    };
    if (!d.ready) {
        showLast();
        return;
    }
    auto fill = [&](float value, float amount, int x0 = 0, int x1 = 1 << 20) {
        Push p = whole;
        p.op = Fill;
        p.x0 = x0;
        p.x1 = std::min(x1, w);
        p.colour[0] = p.colour[1] = p.colour[2] = value;
        p.amount = amount;
        d.draw(cmd, d.noneSet, p);
    };
    auto sprite = [&](const Sprite& t, float amount, int dy, int x0, int x1) {
        if (!t.set || amount <= 0.0f) return;
        Push p{std::max(t.x, x0), t.y + dy, std::min(t.x + t.w, x1), t.y + dy + t.h};
        p.op = DrawSprite;
        p.amount = amount;
        p.spriteX = t.x;
        p.spriteY = t.y + dy;
        d.draw(cmd, t.set, p);
    };
    if (s.menu) {
        Push p = whole;
        p.op = Take;
        d.draw(cmd, d.noneSet, p);
    }
    if (s.kind == Impl::Shot::Kind::Card) {
        fill(0.0f, 1.0f);
    } else if (s.kind == Impl::Shot::Kind::Capture) {
        const bool both = s.sides[0].used && s.sides[1].used;
        const float share = d.share(f);
        const int cut = both ? int(std::lround(float(w) * (s.afterLeft ? share : 1.0f - share))) : w;
        Push p = whole;
        p.op = Sides;
        p.cut = cut;
        if (both && s.soft[0] > 0.0f) {
            p.colour[0] = s.soft[1];
            p.colour[1] = s.soft[2];
            p.colour[2] = share;
            p.soft = s.soft[0];
        }
        d.draw(cmd, d.sideSet, p);
        if (both && s.soft[0] == 0.0f) {
            const float in = smoothed(float(f) / (0.4f * fps_));
            const bool left = s.afterLeft;
            if (left) {
                sprite(d.labels[0], in, 0, 0, cut);
                sprite(d.labels[1], in, 0, cut, w);
            }
            const int half = std::max(1, int(std::lround(float(h) / 720.0f)));
            if (cut > 0 && cut < w) fill(1.0f, 1.0f, cut - half, cut + half);
        }
    }
    const int left = s.frames - s.tail;
    if (f >= left) {
        // Its last frames, under the next shot's first: kept until then.
        const size_t n = size_t(f - left);
        while (d.held.size() <= n) d.held.push_back(makeKept());
        keep(d.held[n].first);
        showLast();
        return;
    }
    if ((s.enter == Impl::Enter::Dissolve || s.enter == Impl::Enter::Wipe) && f < s.enterFrames && size_t(f) < d.held.size()) {
        Push p = whole;
        p.op = Mix;
        p.amount = smoothed(float(f + 1) / float(s.enterFrames));
        if (s.enter == Impl::Enter::Wipe) {
            p.colour[0] = s.enterWay[0];
            p.colour[1] = s.enterWay[1];
            p.colour[2] = p.amount;
            p.soft = s.enterWay[2];
        }
        d.draw(cmd, d.held[size_t(f)].second, p);
    }
    for (const Text& t : d.titles) {
        const float in = float(d.made - t.first) / float(t.fade), out = float(t.first + t.frames - d.made) / float(t.fade);
        const float here = std::min(in, out);
        if (here > 0.0f) sprite(t.sprite, smoothed(here), int(std::lround((1.0f - smoothed(in * 0.5f)) * float(h) * 0.012f)), 0, w);
    }
    if (s.enter == Impl::Enter::Fade && f < s.enterFrames) fill(0.0f, 1.0f - smoothed(float(f) / float(s.enterFrames)));
    if (s.enter == Impl::Enter::Flash && f < s.enterFrames) {
        const float k = 1.0f - float(f) / float(s.enterFrames);
        fill(1.0f, 0.85f * k * k);
    }
    if (s.leaveFrames && f >= s.frames - s.leaveFrames) fill(0.0f, smoothed(float(f + 1 - (s.frames - s.leaveFrames)) / float(s.leaveFrames)));
    if (!d.last.second) d.last = makeKept();
    keep(d.last.first);
    Push p = whole;
    p.op = Show;
    d.draw(cmd, d.noneSet, p);
}

bool Movie::advance(Recorder& recorder, const Recorder::Source& source, std::string& answer) {
    Impl& d = *d_;
    const Impl::Shot& s = d.shot();
    if (d.failed.empty() && (source.image != d.picture.image || source.extent.width != d.picture.extent.width)) d.failed = "the window changed";
    if (d.failed.empty() && d.ready && d.frame < s.frames - s.tail) {
        if (d.made == 0 && !recorder.start(d.recording, source, 0, d.out)) d.failed = recorder.message();
        if (d.failed.empty()) {
            recorder.frame(source, int64_t(d.made) * (1000000 / int64_t(d.recording.fps)));
            if (!recorder.recording()) d.failed = recorder.message();
            ++d.made;
        }
    }
    bool done = !d.failed.empty();
    if (!done && (d.ready || d.frame < 0) && ++d.frame >= s.frames) {
        std::printf("Movie: %s, at %.1f s, after %.0f s\n", s.name.c_str(), float(d.made) / fps_, double(GetTickCount64() - d.startedAt) * 1e-3);
        std::fflush(stdout);
        for (auto& p : d.players)
            if (p) d.finished.push_back(std::move(p));
        d.finished.clear();
        d.begun = false;
        d.commanded = 0;
        if (!s.commands.empty()) d.loadedTrack = -2; // (its look as it was, for the next)
        done = ++d.now >= d.shots.size();
        if (done) --d.now;
    }
    if (!done) return false;
    if (recorder.recording()) recorder.stop();
    char text[96];
    std::snprintf(text, sizeof(text), "ok %d frames (%.1f s), made in %.0f s, ", d.made, float(d.made) / fps_, double(GetTickCount64() - d.startedAt) * 1e-3);
    answer = d.failed.empty() ? text + recorder.path().string() : "error " + d.failed;
    if (d.failed.empty() && (recorder.frames() != uint64_t(d.made) || recorder.dropped())) answer = "error frames were left out: " + answer;
    d.destroy();
    d_.reset();
    active_ = false;
    return true;
}
