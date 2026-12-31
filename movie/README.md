# Making videos

`movie.py` makes a video from a list of shots, with titles, fades and wipes between the original picture and the
path traced one. EP1ReTraced renders it frame by frame, so a slow graphics card only makes it take longer: the
video stays smooth.

You need [Python](https://www.python.org/downloads/) 3.11 or later, and the mod installed in the game (or built
here). Close the game first, then:

```powershell
python movie/movie.py build movie/example.toml
```

The video goes to `movie/out`. `python movie/movie.py --help` lists the options (`--size 3840x2160`, `--final`, `--hdr`...).

## Where shots come from

| Shot | How to make it |
|---|---|
| A camera along a track | `track = 115` with `lap = [2, 4]`: along the race line, in 64ths of a lap. Or `path`: your own points, `[eye x, y, z, look at x, y, z]` each |
| A flight you flew | Start EP1ReTraced on its own, press L, fly, press L again: `flight = "<name>"` (kept in the `flights` folder beside `EP1ReTraced.exe`) |
| A race | In the game, Alt+L starts and stops a capture, Alt+T marks a moment: `capture = "<name>"`, `at = "mark1"` |
| Photo mode | Capture while flying in photo mode (Alt+P): the same `capture`, with `at` inside it. Or `orbit = {}` on a race: the moment frozen, the camera going round the pod |
| Text on black | A shot with none of these |

A capture holds the game's own content (its state, its textures, what it draws). Keep captures to yourself: share the
video, not the capture.

Track numbers: 115 Boonta Training Course, 128 Ando Prime Centrum, 129 Inferno, 130 Beedo's Wild Ride, 131 Howler Gorge,
132 Andobi Mountain Run, 133 Aquilaris Classic, 134 Sunken City, 135 Bumpy's Breakers, 136 Scrapper's Run,
137 Dethro's Revenge, 138 Abyss, 139 Baroo Coast, 140 Grabvine Gateway, 141 Fire Mountain Rally, 142 Mon Gazza Speedway,
143 Spice Mine Run, 144 Zugga Challenge, 145 Vengeance, 148 Executioner, 231 The Gauntlet, 232 Malastare 100,
233 Dug Derby, 315 Sebulba's Legacy, 1 The Boonta Classic.

## What a shot can have

| Setting | Meaning |
|---|---|
| `length`, `at`, `speed` | Seconds; where it begins (seconds `15.0`, a frame `900` or a mark); 0.5 is slow motion |
| `show` | For a race: `"after"` (path traced), `"before"` (the original), `"compare"` |
| `wipe` | `[[seconds, share], ...]`: how much is path traced, from 0 to 1 |
| `soft` | `[softness, x, y]`: that wipe with a soft edge going that way, without the line and labels |
| `hud` | `false`: a race without the game's HUD |
| `pod`, `fov`, `lift` | For a track: a racer (0 to 22) at the start, the field of view, the camera raised |
| `in`, `in_time` | `"cut"`, `"fade"`, `"dissolve"`, `"flash"` or `"wipe"` (with `in_way = [x, y, softness]`) |
| `out`, `out_time` | `"cut"` or `"fade"` |
| `look` | A look's settings during the shot: a value, or `[[seconds, value], ...]` |
| `title` | `"text"`, or `{ text, small, at, for, place, size }`; `place` is `upper`, `top`, `centre` or `bottom` |

`[[title]]` with `over = "<shot>"` puts a title over several shots, from that one's start. `[style]` sets the two labels
(`before`, `after`), `[settings]` the renderer's settings.

The video has no sound: add it in any video editor.
