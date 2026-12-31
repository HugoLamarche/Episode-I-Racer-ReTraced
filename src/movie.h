#pragma once

#include "gpu.h"
#include "recorder.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// A whole video made in one run (the control channel's "movie", movie/movie.py): a script's shots one after
// the other, each rendered as it is shown, with its titles, wipes, fades and dissolves drawn over the picture
// on the GPU, straight into the recorder. Nothing is kept in between.
//
// Its shots: a flight over a track (this EP1ReTraced), a capture made in the game (the DLL's player, which sends
// the game's own picture and the path traced one through pipes), a card (black). The script is written by
// movie/movie.py from the shot list; a line each:
//   fps <n> | codec h264|h265 | qp <n> | height <n> (0: the window's)
//   shot <name>            begins one, then:
//     track <model> <pod>  | card | (neither: a capture, its sides below)
//     frames <n>           preroll <n>
//     c <eye xyz> <look at xyz> <fov>              one a frame
//     enter cut|fade|flash|dissolve|wipe <frames>  leave cut|fade <frames>
//     enterway <x> <y> <softness>   the way the entering wipe goes
//     side after|before <width> <height> <a name: letters and digits>   its frames come through the pipe
//                      \\.\pipe\ep1retraced_movie_<name>, open from the shot's start: the tool starts what sends them
//     use after|before <which of the player's frames, one a frame>
//     wipe <frame> <share path traced 0..1>        afterleft 0|1
//     soft <softness> <x> <y>       that wipe without its line and labels, a soft edge going that way
//     do <frame> <command>          a control command (a look's setting, a preset, ui...) from that frame on
//     menu                          EP1ReTraced's own menu is in the picture
//   title <first frame> <frames> <fade frames> <place> <size> <kind>\t<text>\t<small text>
//   label after|before\t<text>
class Movie {
public:
    Movie();
    ~Movie();
    // picture: the frame without EP1ReTraced's UI, drawn into and recorded; shown: what the window gets.
    bool start(Gpu& gpu, const std::string& shaderDir, const std::filesystem::path& script, const std::filesystem::path& out,
               const Image& picture, const Image& shown, float paperWhite, std::string& error);
    bool active() const { return active_; }
    float fps() const { return fps_; }
    // The track (and pod) to be loaded before the next frame; false when none is.
    bool wantsTrack(int& model, int& pod) const;
    void trackLoaded();
    // The next control command due by this frame; false when none is.
    bool command(std::string& command);
    // The camera for this frame (eye, look at, field of view); null: not a track's.
    const std::array<float, 7>* camera() const;
    // Before a frame is drawn: what it takes in is fetched.
    void prepare();
    // Over the frame just encoded, in its command buffer.
    void compose(VkCommandBuffer cmd);
    // After it: recorded, on to the next. True when it is all done (answer: how it went).
    bool advance(Recorder& recorder, const Recorder::Source& source, std::string& answer);

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
    bool active_ = false;
    float fps_ = 60.0f;
};
