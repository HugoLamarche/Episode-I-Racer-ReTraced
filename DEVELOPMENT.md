# Development

How EP1ReTraced works, its command line and its tools. [README.md](README.md) has how to build it.

## Two programs

- **`ddraw.dll`** (`ddraw/`, 32-bit like the game, Direct3D 11): a replacement for the game's DirectDraw. It draws the game
  itself, and shares with the path tracer what the game is showing each frame: the camera, the track, the pods and their
  animated parts, the effects (`src/swe1r_bridge.h`). It starts the path tracer.
- **EP1ReTraced** (`src/`, `shaders/`, 64-bit, Vulkan): the path tracer. It reads the game's models and textures
  (`out_*block.bin` in its `data/lev01` folder), builds the scene the game is showing, traces it, and shows it in the game's
  window with the game's HUD over it (`src/swe1r_picture.h`).

The renderer only knows a textured triangle scene (`src/mesh_scene.h`), its sky and its lights: the parts made for this
game are in `src/swe1r*` and `ddraw/`.

Built with C++20 (the DLL: C++17), CMake and Ninja, Slang shaders compiled to SPIR-V, volk, vk-bootstrap, VMA, SDL3, Dear
ImGui and NVIDIA Streamline.

## Settings files

- `data/`: the looks and materials. EP1ReTraced uses the `data` folder beside its exe, else (a build) the repository's, so
  that saving from the menu changes the files here.
- `%APPDATA%\EP1ReTraced\settings.ini`: this computer's settings, `[standalone]` and `[in the game]`. `--settings FILE` uses
  another.

## Rendering

- **Scene** (`src/swe1r.cpp` to `src/mesh_scene.h`). The game's models are walked (groups,
  transforms, level-of-detail and selector nodes) and their N64-style display lists and textures
  (RGBA32, CI4/CI8 with an RGBA5551 palette, I4/I8) decoded into one triangle scene: vertices with
  UV and baked colour, a material per triangle, every texel in one buffer. Groups the game moves
  (pods, animated track parts, characters' joints, debris) are their own BLAS and TLAS instance,
  placed every frame where the game draws them; a skinned group is rebuilt every frame.
- **Path tracer** (`shaders/pathtrace.slang`). Perspective primary rays, inline ray queries. Opaque
  triangles are resolved in hardware; cutouts are alpha-tested and translucent surfaces are
  stochastic in the ray-query loops of both camera and shadow rays; glowing translucent layers in
  front of the camera (the engines' fire) are blended as the game blends them. Textures are sampled
  in the shader (repeat, mirrored or clamped as the game's samplers, bilinear). Surfaces are
  Lambert with a GGX lobe, from each texture's maps (below).
  The game's vertex colours carry its baked lighting, so by default only the textures are used and
  the path tracer does the lighting.
- **Sky and sun.** Every track has a sky dome (its `0xD066` node) that the game draws round the
  camera. It is kept out of the scene and becomes the sky and the light: baked into a lat-long
  radiance map with tables to importance-sample it, seen at full resolution straight from the
  camera (its moving pieces, like the asteroid belts, turning as in the game), and sampled at every
  diffuse vertex (next-event estimation, MIS against the bounce). A sun is placed where the painted
  sky is brightest (Tatooine has two). The alternative is a physical sky (`shaders/sky.slang`:
  single scattering, Hillaire 2020 parameters, a drifting cloud layer, stars at night).
- **Materials made from the textures** (`src/material.cpp`). The game's textures are only colours,
  so at load time each one gets its maps: height, roughness and metallic (one RGBA8 map), emission
  (its colour and a mask) and a normal map from the height. Each map comes from the same mask: a
  smoothstep over the texel's luminance or saturation, times an optional colour key (near or away from it, Oklab
  distance), maybe inverted and shaped again, then a range of values. Without settings a texture is
  flat: roughness 0.6, not metallic, no glow, no relief. A glow keeps the light's colour where the
  art paints a white core: greyer texels take their saturated neighbours' colour. Settings are per
  texture in `data/swe1r_material.json`, edited live in the Textures tab (previews of the albedo,
  mask and result, an eyedropper, copy and paste, a selection whose textures all take each edit, presets: named settings textures are linked to, edited once for all of them with Edit the preset; a linked texture's settings show the preset's greyed, and a blue box in front of one makes it the texture's own, unticked it follows the preset again); the picture can show any
  map instead (Show). A texture's use (the mesh group clicked) can have settings of its own: only
  the fields ticked there ("This use only": the texture's settings greyed, a blue box makes one the group's own), the rest following the texture's. Relief bends the shading normal and, with a depth, shifts the texture
  coordinates (parallax).
- **Glowing textures.** The game's data does not mark its lights, so glowing textures are chosen
  by hand (their emission map, above). The glowing triangles are lights: each diffuse vertex
  picks one by its share of the light and sends one shadow ray (MIS against the bounce); moving
  ones (the pods' engines) are a second list.
- **Light streaks** (their look per track in `data/swe1r_looks.txt`) and the binder beams between
  the pods' engines are path traced lights; the game's blended effects (explosions, debris) are traced too.
- **Height fog and light shafts, heat haze** behind the engines, and a **glare** (bloom and a
  star) round bright lights, all per track in `data/swe1r_looks.txt` (the Looks tab: saved for a track or as the default).
- **Denoising.** DLSS Ray Reconstruction (diffuse and specular albedo, normal and roughness, the
  specular hit distance as guides), or an SVGF denoiser (`shaders/denoise.slang`: reprojection,
  luminance moments, 5 edge-aware a-trous iterations) followed by DLSS Super Resolution, or a
  progressive average. Radiance is capped and every buffer that feeds a history kept finite.
- **Output.** A hue-preserving tone curve shared by SDR and HDR (HDR extends the highlights to the
  display's peak), then sRGB or PQ/Rec.2020. Inside the game in HDR, the DLL presents the picture
  as HDR10 (or scRGB). Eye adaptation follows the scene's mean log luminance.
- **Frame Generation** gets depth, motion and a HUD-less copy each frame, so the menu stays sharp.

## Command line

| Flag | Effect |
|---|---|
| `--swe1r N` | Load model N (a track, e.g. 115 = Boonta Training Course) |
| `--swe1r-model N` | One of the game's other models alone (a character, a pod), at rest |
| `--swe1r-dir DIR` | The game's `data/lev01` folder (default: found next to an installed EP1ReTraced, else the Steam install) |
| `--swe1r-pod N` | The pod of racer N (0..22, the game's order) at the start |
| `--swe1r-view-start` | Start behind the start line |
| `--swe1r-tint T` | How much the baked vertex colours tint the textures (0..1) |
| `--swe1r-one-sun`, `--swe1r-all-streaks` | Leave out Tatooine's second sun; light streaks whatever the track |
| `--swe1r-sun S` | How much of the physical sun is kept under the track's own sky (0..1) |
| `--swe1r-no-fog`, `--swe1r-fog V T S F`, `--swe1r-heat H` | Height fog off or set (visibility, thickness, sun, forward share); heat haze strength |
| `--swe1r-no-looks` | Ignore `data/swe1r_looks.txt` |
| `--swe1r-texture N` | Open the menu's Textures tab on texture N |
| `--no-follow` | Ignore a running game (its track and camera): a standalone run while the game plays |
| `--stats` | Start with the stats shown (F) |
| `--menu-tab NAME` | Open the menu on that tab (Settings, Looks, Sky, Camera, SWE1R, Textures, Debug, Keys; `Textures/Emissive`: one of its map tabs too) |
| `--material-view N` | Show a material map instead of the picture: 1 albedo, 2 roughness, 3 metallic, 4 emission, 5 height, 6 normals |
| `--material-selftest` | Check the material math (masks, Oklab, JSON) and quit |
| `--physical-sky` | The physical sky, sun and clouds instead of the track's own sky |
| `--swe1r-replay FILE` | Play a capture (see Captures) |
| `--replay-from AT`, `--replay-speed N` | Start there (a frame, a tag, `tag+frames`); play N times as fast |
| `--replay-shots A,B,...`, `--replay-hold N`, `--replay-out DIR` | Save a PNG at each of those points (holding the frame N frames to converge) into DIR, then quit |
| `--eye X Y Z`, `--look X Y Z`, `--up X Y Z`, `--fov DEG` | Free fly camera position, target, up and field of view (scene units; a replay with `--eye` is seen from there) |
| `--from-picture FILE` | Start from what a saved picture records: its command line, settings and look |
| `--settings FILE` | Another settings file than `%APPDATA%\EP1ReTraced\settings.ini` (tests) |
| `--replay-moving` | Replay pictures while moving (with motion blur), not held still |
| `--size WxH` | Window size in pixels |
| `--hdr`, `--sdr`, `--peak-nits N`, `--paper-white N` | Output mode and display values (default: what Windows reports) |
| `--dlss MODE`, `--no-rr`, `--fg`, `--no-fg` | DLSS mode; SVGF + DLSS SR instead of Ray Reconstruction; Frame Generation on or off (by default on, off for tools) |
| `--no-vsync` | Start with vsync off (the Rendering tab's VSync; on by default, inside the game too) |
| `--raw`, `--bounces N`, `--exposure E` | Denoiser off, bounces, exposure |
| `--time H`, `--day-cycle` | Time of day (hours), day cycle on |
| `--clouds C`, `--cloud-size N`, `--wind S`, `--wind-dir D`, `--no-wind` | Physical sky's clouds and wind |
| `--menu` | Start with the menu open |
| `--quit-after S`, `--screenshot FILE` | Quit after S seconds (prints frame times); with it, save the last frame as PNG |
| `--stability N` | At exit, render N frames with a frozen camera and print the mean frame-to-frame change |
| `--swe1r-picture` | (Used by the DLL) render into the game's window instead of EP1ReTraced's own |

`--record` starts a recording at once (`--quit-after` ends and saves it), with `--record-codec h264|h265|av1`,
`--record-444`, `--record-qp N` for that run; `--record-audio-pid N` records that process's sound
(a test of the capture without the game).

## Captures

Alt+L in the game captures everything the DLL shares with EP1ReTraced and everything the game draws, each frame, into
`ep1-retraced\captures\*.swcap`. A number in `ep1-retraced\capture_fps.txt` keeps it at that many frames a second.

- `EP1ReTraced --swe1r-replay FILE` plays it without the game: Space pauses, Left and Right step a frame (Shift: 5 s), Home
  goes to the start.
- `--replay-shots mark1,race-start+200 --replay-hold 64` saves pictures of those moments. Playing is deterministic, so a
  change can be checked against pictures made before it.
- `python tools\capinfo.py FILE` lists its tags; `--at mark2+30` shows the game's state there.

## Tools

| Tool | What it does |
|---|---|
| `tools/package.ps1` | The release: folder, zip, installer and checksums, in `dist` |
| `tools/smoke_test.ps1` | Goes through the 25 tracks without the game, and makes a report with pictures and speeds in `dist\smoke` |
| `tools/capinfo.py` | What is in a capture |
| `tools/ep1retraced_control.py` | Starts EP1ReTraced with its control channel and sends it commands (`help` lists them). [SECURITY.md](SECURITY.md) describes the channel |
| `tools/ep1retraced_mcp.py` | The same for tool clients that speak MCP |
| `movie/movie.py` | Videos from a shot list ([guide](movie/README.md)) |
| `tests/build.ps1` | The damaged capture tests, with the compiler's memory checker |

## Releases

Pushing a tag `v*` builds the release on the maintainer's computer (`.github/workflows/release.yml`) as a draft, which is
then checked and published by hand. That computer is connected for one release at a time and refuses any other job, such as
one from a pull request.
