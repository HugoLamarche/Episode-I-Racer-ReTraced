// EP1ReTraced's reading of captures (swe1r_replay.cpp) on damaged ones: fuzz64 <capture> <seed> <how many> <scratch file>
#include "damage.h"
#include "swe1r_replay.h"
int main(int argc, char** argv) {
    Damage d;
    if (argc < 5 || !d.begin(argv[1], uint32_t(std::atoi(argv[2])), 3u << 20)) return 2;
    int opened = 0;
    size_t frames = 0;
    for (int i = -1; i < std::atoi(argv[3]); ++i) { // (the first unharmed)
        Damage::write(argv[4], i < 0 ? d.whole : d.next());
        swe1r::Replay r;
        std::string error;
        const bool ok = r.open(argv[4], error);
        if (i < 0 && !ok) return std::printf("the whole one: %s\n", error.c_str()), 3;
        if (!ok) continue;
        ++opened;
        for (size_t f = 0; f < r.frameCount() && f < 12; ++f) frames += r.go(f);
        for (int k = 0; k < 4; ++k) frames += r.go(d.pick(uint32_t(r.frameCount())));
        float cam[7];
        r.camera(r.time(r.index() < r.frameCount() ? r.index() : 0), 0.3, cam);
        for (const char* n : {"race:", "mark1+5", "99999999999999999999", "#", "-5"}) r.find(n);
    }
    std::printf("EP1ReTraced: %d of %s damaged captures opened, %zu frames read, no fault\n", opened - 1, argv[3], frames);
}
