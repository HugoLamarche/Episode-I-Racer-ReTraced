# EP1ReTraced features

## Path tracing
- The whole scene path traced under the game's own HUD, menus and races: tracks, pods, engines, sky,
  effects (explosions, debris).
- Sunlight with soft shadows, Tatooine's second sun, the track's own sky as the light.
- Glowing textures, the engines' fire, the light streaks and the binder beams are real lights.
- Reflections of the real scene on metal and glossy surfaces.
- Materials made from the original textures: roughness, metallic, relief (normal maps and parallax),
  glow.
- Height fog with light shafts, heat haze behind the engines, glare (bloom and a star) round bright
  lights.
- Motion blur: path traced, the track's and the pods' each with its own strength.
- A look tuned per track (all 25): exposure, fog, sun and sky, glare, heat haze, light streaks.
- Detailed racers: the pods at full detail, not the game's far versions.

## NVIDIA RTX
- DLSS Super Resolution (Quality to Ultra Performance).
- DLSS Ray Reconstruction (the denoiser), or an SVGF denoiser.
- DLSS Frame Generation, inside the game's window, on by default where the card has it.
- NVIDIA Reflex (low latency).

## Display
- HDR output (HDR10 inside the game), with peak and paper white; SDR.
- The game's resolution and window set from EP1ReTraced's menu.
- VSync, texture filtering, exposure and eye adaptation, field of view.

## Original vs path traced
- O / P / U: a wipe to the original game's picture, to path traced, or half and half, animated (its
  time, easing, side and line set in the menu).
- Also in photo mode, free fly and replays: there a picture made the original's way (textures and
  baked vertex colours, the game's fog and sky).

## Photo mode and pictures
- Alt+P: the race pauses and the camera flies (keyboard and mouse, or a controller).
- Alt+I: a picture in `Pictures\EP1ReTraced`, carrying its settings and look (its view can be found again).

## Video recording
- Alt+R: an MP4 encoded by the GPU (H.264, H.265, AV1), SDR or HDR10, with the game's sound, without
  EP1ReTraced's menu.
- "The original game too": the original's picture recorded at the same time into a second file, for
  side-by-side comparisons.
- Size, frame rate (fixed or variable), bitrate and the encoder's settings in the menu.

## Controllers and force feedback
- Any controller SDL knows (Xbox, DualSense, others) as the game's controller, every action mapped
  freely, with deadzones, steering and response curves.
- The controller in the game's menus (as a keyboard).
- The game's force feedback played on the controller: both motors, the Xbox triggers' motors.
- DualSense: adaptive triggers (the G-forces in the throttle, mud and ice), the brake pedal's feel,
  HD haptics on USB (the engine at its own frequency, impacts as thumps).
- A kick on the throttle's trigger when the boost is ready.

## Menu and ease of use
- Alt+M: the menu (settings, looks, camera, controller, textures, recording, keys, about). It opens at each
  start until turned off.
- Alt held: the menu while held, on its Keys tab.
- Headlights: a spot on each of the pod's engines, on as a race starts; F or the left stick's click toggles them.
- Alt+F: stats (frame times, fps, render size, DLSS; the game's fps).
- If EP1ReTraced cannot start (no ray tracing GPU, a file missing), the game says so on its screen and
  runs as the original.
- An installer: finds the Steam game, keeps the game's own DirectDraw for the uninstall, keeps edited
  looks on an update.

## EP1ReTraced on its own
- A track viewer: any track in free fly (keyboard and mouse, or a controller).
- Time of day and a day cycle; a physical sky with clouds and wind, instead of the track's own.

## For tinkerers
- The look and texture editors: per track looks, texture materials with presets (generic, per planet,
  per track, each built on the one before), saved to text files.
- Session capture (Alt+L, marks with Alt+T) and playback in EP1ReTraced.
- Videos from a shot list (`movie/`): flights, captured races, titles, wipes, fades, in SDR or HDR10.
- A control channel for scripts, off by default.
