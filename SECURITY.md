# Security

EP1ReTraced is a mod: it runs inside the game and changes how it draws. Some of what that takes can look alarming in a
scan or a code review. This page lists it all, with where to find it in the source.

## In short

- **No internet.** EP1ReTraced's own code makes no connection, collects nothing and does not update itself. "Report an issue" opens
  a GitHub page in your browser when you click it, with your version, graphics card, driver, processor, memory, Windows
  version and picture settings filled in for you to read, change, post or not.
- **No administrator rights needed** by the mod, no service, no driver, nothing that starts with Windows. (Windows may
  ask for them if the game's folder needs them, or because the game's own exe does.)
- **Everything is in this repository**, except NVIDIA's libraries (DLSS, Streamline, Reflex), which are NVIDIA's own
  signed files. NVIDIA's licence lets it update those libraries itself; EP1ReTraced does not turn that on
  (`src/streamline.cpp`, `pref.flags`).

## What it does on your computer

| What | Why | Where |
|---|---|---|
| The game loads its `ddraw.dll` | The game draws through DirectDraw, and looks for this DLL in its own folder first. The installer keeps the one that was there and uninstalling puts it back | `ddraw/` |
| It changes the game's code in memory | To know which models are drawn and where. Only the game's own process, never its files; each place is checked first, and a game that is not the expected version is left alone | `ddraw/src/game.cpp`, `installHooks` |
| It redirects some of the game's calls to Windows | The controller, the mouse in the menu, and the display settings the game keeps in the registry: it gets the resolution chosen in EP1ReTraced's menu, and nothing is written there | `ddraw/src/input.cpp`, `vpad.cpp`, `display.cpp` |
| It starts `ep1-retraced\app\EP1ReTraced.exe` without a window | That is the path tracer. It closes with the game. If you build your own, a text file you add (`ep1-retraced\ep1retraced.txt`) names it instead | `ddraw/src/game.cpp`, `launchTracer` |
| It reads whether Alt and the mouse buttons are down | Its shortcuts. Nothing is hooked outside the game. While EP1ReTraced's menu or photo mode is open, the keys typed in the game's window go to it, as to any menu; they are not logged. Only a session capture (Alt+L), which you start yourself, keeps the keys pressed in EP1ReTraced's menu and photo mode, to play them back | `ddraw/src/input.cpp` |
| The two programs share memory and textures | How the picture goes from one to the other | `src/swe1r_bridge.h`, `src/swe1r_picture.h`, `ddraw/src/picture.cpp` |
| It records the game's sound while you record a video | The game's process only, never the microphone or other programs | `src/audio_capture.cpp` |
| It changes two of the game's settings files, `current_control.map` (the joystick's part) and `force.cfg`, in `data\config\current` | So the game answers to EP1ReTraced's controller and force feedback. The originals are kept beside them, and uninstalling puts those settings back | `ddraw/src/vpad.cpp`, `writeControls` |

The installer adds `ddraw.dll`, the `ep1-retraced` folder and a controller layout (`data\config\EP1RETRACED PAD`) to the
game's folder. Apart from the two settings files above, the mod itself writes only to: the game's `ep1-retraced` folder, `%APPDATA%\EP1ReTraced` (settings), `Pictures\EP1ReTraced`,
`Videos\EP1ReTraced`, the temporary folder, and `%LOCALAPPDATA%\EP1ReTraced` while the control channel is on.

## The control channel

EP1ReTraced can take commands from a script (`tools/ep1retraced_control.py`), for making videos and for development.

- **Off unless you turn it on**, in the menu's Debug tab or with `--control`.
- **This computer only**: it listens on `127.0.0.1`, which other computers cannot reach.
- **With a key**: random, new at each start, in a file in your own user folder. Without it, a connection is closed at its
  first line, so a web page in your browser cannot use it.
- **It cannot start programs.** Turned on from the menu, the only files it can write where a script chooses are pictures,
  in the temporary folder. Videos need an EP1ReTraced that the script started itself.

## Playing captures: rundll32

The video script (`movie/movie.py`) plays captures with the mod's own `ddraw.dll`. As that DLL is 32-bit, the script has
Windows' `rundll32.exe` call its `EP1ReTracedReplay` function (`ddraw/src/replay.cpp`). Malware is known to use `rundll32`
too, so a scanner may point it out. The mod never does this while you play: only running that script does.

## Captures and pictures from other people

A capture (`.swcap`) is data, not a program, and what it holds is checked while it is read. The tests in `tests/` play
thousands of damaged ones under a memory checker. Still, play only captures from people you trust, and do not share yours:
they hold the game's own content.

A picture saved by EP1ReTraced records its view, look and settings, and `--from-picture` starts from them. Only the view's
numbers, the look and the picture settings are taken: a picture cannot turn on the control channel or choose files.

## The files you download

- Releases are built from a tag of this repository, and come only from its Releases page.
- They are **not code-signed**, so Windows SmartScreen may warn about them. `SHA256SUMS.txt`, beside each release, lets you
  check your download: `Get-FileHash <file>` in PowerShell must show the same value.
- An antivirus may dislike a mod that replaces a DLL and changes a game in memory. You can build it yourself instead: see
  the [README](README.md#building).
- The libraries a build downloads are pinned: each one's exact version and SHA-256 are in `CMakeLists.txt` and
  `tools/fetch_streamline.ps1`, and a file that differs is refused.

## Reporting a problem

Please report a security problem privately: on the repository's **Security** tab, **Report a vulnerability**. For anything
else, open an issue.
