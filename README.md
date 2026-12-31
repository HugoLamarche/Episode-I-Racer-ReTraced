# Episode I Racer: ReTraced

![The start of a race in Boonta: path traced on the left, the original game from 1999 on the right](docs/thumbnail.jpg)

**Star Wars Episode I Racer (1999), path traced.** A free, open source, unofficial mod that replaces the game's lighting
with real light, shadows and reflections, in real time. The races, the physics and the HUD are the game's own.

You need your own copy of the game: none of it is included here.

## What you get

- **Path tracing** on all 25 tracks and every pod: suns, engines, signs and lava all light the scene.
- **Reflections, fog, light shafts and heat haze**, with a look tuned for each track.
- **HDR**, and DLSS with Ray Reconstruction and Frame Generation.
- **The original one key away**: wipe between the two pictures while you race, or show half of each.
- **Headlights** for the dark tunnels.
- **Photo mode and video recording**, up to 4K, in SDR or HDR.
- **Any controller**, with force feedback, and haptics on a DualSense.
- **Editors** for the light, the weather and every material, live in the game.

[FEATURES.md](FEATURES.md) has the whole list.

## Requirements

- *Star Wars Episode I Racer* from Steam. The GOG version should work too, but has not been tried
- Windows 10 or 11 (64-bit)
- An NVIDIA RTX graphics card with a recent driver. Tested on an RTX 4090 and an RTX 5080 (thanks to Sollidottingen
  for testing on the 5080 and for the beta testing). Other cards with hardware ray tracing have not been tried, and would
  run without DLSS

## Install

1. Download `EP1ReTraced-Setup-<version>.exe` from the
   [Releases page](https://github.com/HugoLamarche/Episode-I-Racer-ReTraced/releases).
2. Close the game and run it. It finds the game by itself; you can choose another folder.
3. Start the game as usual. EP1ReTraced's menu opens on its list of keys.

Windows may warn that the file is from an unknown publisher, because it is not signed. [SECURITY.md](SECURITY.md) explains
how to check your download, and everything the mod does on your computer.

**To update**, run the new setup over the old one. Your settings are kept, and so are looks you edited (the new version of
such a file is put beside it, as `<file>.new`).

**To uninstall**, use Windows' list of installed apps. The game's original `ddraw.dll` and controller settings are put back,
and your saved game isn't touched. It asks before removing your captures or your settings, and moves them to the Recycle
Bin. You don't need Steam's "Verify integrity of game files".

**Careful: "Verify integrity" resets your saved game**, with or without this mod. Copy the game's `data\player` folder
first. If you've used it and the mod is gone, run the setup again.

**Without the installer**: in the game's folder, the one with `SWEP1RCR.EXE`, rename `ddraw.dll` to `ddraw.dll.original`,
then copy in what is in `EP1ReTraced-<version>.zip`. To remove it, delete `ddraw.dll` and give the original its name back;
the rest is in the `ep1-retraced` folder, with your captures. In `data\config\current`, the files ending in
`.ep1retraced-original` are your controller settings from before.

## In the game

| Key | What it does |
|---|---|
| Alt+M | The menu. It opens at each start until you check "Do not show at startup" |
| Alt held | The menu while you hold it |
| F | Headlights on or off (left stick click on a controller) |
| O / P | Wipe to the original picture / to path traced |
| U | Half and half |
| Alt+P | Photo mode: the race pauses and the camera flies (WASD, E and Q, mouse, or a controller) |
| Alt+I | Save a picture, in `Pictures\EP1ReTraced` |
| Alt+R | Start or stop a video recording, in `Videos\EP1ReTraced` |
| Alt+F | Frame rate and other figures |
| Alt+L | Start or stop a session capture, to render the race again later |
| Alt+T | Mark a moment in the capture |

Use the left Alt key. The menu's Keys tab has this list too.

### Controllers

Plug it in and play: the menu's Controller tab sets every button, stick and trigger, and the strength of the force
feedback. A DualSense also gets haptics (with its USB cable) and adaptive triggers. If you use a racing wheel, turn the
EP1ReTraced Gamepad off in that tab, so that the game sees your wheel itself.

### If it runs slowly

In the menu's Settings tab, choose a faster DLSS mode or lower the number of bounces. Frame Generation is on by default on
cards that have it (GeForce RTX 40 series and newer).

### If something is wrong

If the path tracer cannot start, the game says why at the top left and runs as the original. Two logs in the game's
`ep1-retraced` folder tell more: `ep1retraced.log` and `ddraw.log`.

"Report an issue" at the top of the menu opens a new issue on GitHub with your version and graphics card filled in. Adding
the two logs helps a lot; read them first, as they show folder names, which can include your Windows user name.

## EP1ReTraced on its own

`ep1-retraced\app\EP1ReTraced.exe` also runs without the game, as a track viewer and editor (it still reads the game's
files). The keys are the same without Alt (except Alt+F), and:

| Key | What it does |
|---|---|
| WASD, E and Q, mouse | Fly (a controller works too) |
| Wheel, Shift, Ctrl | Speed, faster, slower |
| M | The menu: tracks, time of day, looks, materials |
| L | Start or stop keeping your flight, for a video |
| Alt+Enter | Full screen |
| Esc | Quit |

## Making videos

[`movie/`](movie/README.md) makes a video from a list of shots: flights over the tracks, races captured in the game,
titles, wipes from the original to path traced. The mod's teaser was made with the same tools.

Captures (`.swcap`) hold the game's own content. Share your videos, not your captures.

## Changing the looks

Every look and material is a value in two text files, made from the game's own textures: no new textures are added.

- `swe1r_looks.txt`: each track's exposure, fog, sun, sky, glare and heat haze (the Looks tab).
- `swe1r_material.json`: how rough, metallic, glowing or raised each texture is, with shared presets (the Textures tab;
  Alt+click a surface to pick it).

They are in `ep1-retraced\app\data`. The menu's Save buttons write them, and keep the version before as `.bak`.

## Building

You need Visual Studio 2022 or its Build Tools (with C++), the [Vulkan SDK](https://vulkan.lunarg.com/), Git, and
[Inno Setup 6](https://jrsoftware.org/isinfo.php) for the installer. From a plain PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File tools\fetch_streamline.ps1   # once: NVIDIA's DLSS and Streamline
powershell -ExecutionPolicy Bypass -File tools\package.ps1 -Build     # everything, into dist\
```

Or a part at a time: `build.ps1` makes the path tracer (`build\release`), `ddraw\build.ps1` the DLL (`ddraw\build`). To
have the game start your own build, put the full path of your `EP1ReTraced.exe` in a text file,
`ep1-retraced\ep1retraced.txt` in the game's folder.

[DEVELOPMENT.md](DEVELOPMENT.md) explains how it works, the command line and the tools.

## Legal

Unofficial: not affiliated with or endorsed by Lucasfilm, Disney, LucasArts or Aspyr. Star Wars and Star Wars Episode I
Racer are trademarks of Lucasfilm Ltd. This project includes none of the game's files: it reads them from your own copy,
which you need.

EP1ReTraced's own code is under the [MIT licence](LICENSE). NVIDIA DLSS, Reflex and Streamline are NVIDIA's, used under
their own licences, which come with each release in `THIRD-PARTY-NOTICES.txt`. NVIDIA, the NVIDIA logo, DLSS, GeForce RTX
and NVIDIA Reflex are trademarks and/or registered trademarks of NVIDIA Corporation in the U.S. and other countries.

With thanks to the OpenSWE1R community, for its research on the game's formats.
