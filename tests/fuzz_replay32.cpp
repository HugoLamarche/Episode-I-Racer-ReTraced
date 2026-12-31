// The DLL's player (replay.cpp and the renderer) on damaged captures: fuzz32 <capture> <seed> <how many> <scratch file>
#include "damage.h"
#include "../ddraw/src/replay.cpp"
int main(int argc, char** argv) {
    Damage d;
    if (argc < 5 || !d.begin(argv[1], uint32_t(std::atoi(argv[2])), 3u << 20)) return 2;
    logTo("fuzz.log");
    HWND window = CreateWindowA("STATIC", "fuzz", WS_OVERLAPPEDWINDOW, 0, 0, 320, 240, nullptr, nullptr, nullptr, nullptr);
    g_renderer.setReplay(true, nullptr);
    if (!g_renderer.init(window, 640, 480)) return 4;
    int opened = 0, frames = 0;
    for (int i = -1; i < std::atoi(argv[3]); ++i) {
        Damage::write(argv[4], i < 0 ? d.whole : d.next());
        std::string error;
        const bool ok = open(argv[4], 2, error);
        if (i < 0 && !ok) return std::printf("the whole one: %s\n", error.c_str()), 3;
        if (ok) {
            ++opened;
            for (size_t f = 0; f < g_gfx.size() && f < 12; ++f, ++frames) {
                play(g_gfx[f]);
                g_renderer.presentReplay();
            }
            for (const char* n : {"race:", "mark1+5", "99999999999999999999", "#", "-5"}) findFrame(n, g_gfx.back().header.frame);
        }
        g_renderer.setTexture(nullptr);
        for (auto& [k, s] : g_textures) if (s) s->Release();
        g_textures.clear(); g_blobs.clear(); g_gfx.clear(); g_tags.clear();
        if (g_file) std::fclose(g_file), g_file = nullptr;
        if (g_decompressor) CloseDecompressor(g_decompressor), g_decompressor = nullptr;
    }
    std::printf("DLL: %d of %s damaged captures opened, %d frames drawn, no fault\n", opened - 1, argv[3], frames);
    std::fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 0);
}
