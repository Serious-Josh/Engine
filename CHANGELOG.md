# Changelog
All notable changes will be documented in this file.

The format of this changelog is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/)
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.7.0] - 2026-12-22

### Added
- **Rendering**: Working color space setting (Project Settings > Rendering >
"Working color space"): Rec.709 (default, unchanged) or Rec.2020. In the
Editor it switches live, without a restart (about 5 s: shaders and pipelines
rebuild and lighting histories restart). Build game cooks with the project's
choice. In Rec.2020 material, light, decal, environmental map, haze, mist,
and sky colors are converted once on input, and the outputs converted back
for display.
- **Rendering**: In Rec.2020 the sky uses scattering coefficients at Rec.2020's
wavelengths, AgX tonemapping takes Rec.2020 input directly, and SDR output softly
compresses colors outside Rec.709 instead of clipping them.
- **Color**: Color input modes for light, material emission, and decal emission
colors: Linear sRGB (Rec.709), Linear Display P3, Linear Rec.2020, Kelvin (lights
only), and Wavelength (380-700 nm), plus a Purity slider that pushes a color toward
the edge of the gamut at the same hue and brightness.
- **HDR**: HDR output compresses colors into the display's own gamut (read from
Windows, or Display P3 as a fallback), with a Display gamut setting (Auto / 
Display P3 / Rec.2020) under Manual brightness.
- **HDR**: With HDR output on, the color controls' swatches show the true color,
including colors beyond sRGB, with markers for colors beyond sRGB or beyond
the display's gamut.
- **Debug**: Session override for the working color space in the Debug panel.
- **Post-processing**: Post-processing system, with every effect off by default.
The look is set per project (Project Settings > Post Processing), per scene (Scene
Inspector > Post Processing), and by Post Volumes (box or sphere, blend distance,
priority, weight) that blend in at the camera. Low/Medium/High quality tiers; built
games carry all of it.
- **Post-processing**: Camera lense settings on the Camera component (sensor, aperature,
aperature blades, focus), used by depth of field and motion blur.
- **Post-processing**: Bloom, sun glare (aperature star), halation, lens dirt, and sun
ghosts; sun glare and bloom follow the sun's visibility.
- **Post-processing**: Color grading: LUT, white balance, CDL, .cube import, and "Export
grading frame" for grading in other tools. The 65³ grading LUT is baked off the render
thread.
- **Post-processing**: Chromatic aberration, vignette, film grain, and lens distortion.
- **Post-processing**: Per-object motion blur with a true shutter, and a Trail style
per camera. A new Render Options component lets objects opt out of motion blur.
- **Post-processing**: Depth of field from the physical lens or artist-set ranges,
with autofocus and aperature-blade bokeh.
- **Editor**: Viewport Overlays > Post Processing toggle (Editor session only; Play
always shows post-processing).

### Changed
- **HDR**: Editor panels and UI always use Windows' SDR white level, whatever
the HDR paper white setting; the paper white setting (Auto or Manual) only affects
the viewport image.
- **Materials**: Thin-film colors are converted from XYZ to the working color
space instead of CIE 1931 RGB.
- **Decals**: Decal color and emission color are stored as linear values (decal
material schema 2). Older decal materials still load and look the same.
- **Editor**: Double-clicking any slider now opens it for typing and puts back
the value it had before the click.
- **Code**: "Colour" is spelled "color" throughout the entire engine (code, UI,
and settings). No British.
- **Path Tracing**: Ray queries skip procedural geometry (Engine only builds triangle
geometry). Same image; test scenes about 0.13 to 0.28 ms faster.
- **Path Tracing**: First step of the wavefront path tracer conversion: the
second-bounce kernel is split into a shading kernel, a lean ray-tracing kernel
(shadow and continuation rays only) and a third-bounce shading kernel, with compacted
per-material querues and indirect dispatch. The image is bit-identical to before.

### Fixed
- With HDR output and Frame Generation both on, generated frames were clipped at
paper white, so highlights flashed and image darkened on every other frame. Frames
now go to DLSS Frame Generation as HDR10 (PQ) and are decoded back afterwards;
generated and real frames match.
- The HDR present shader was missing from the packaged shader list for built games.

## [0.6.0] - 2026-12-21
### Added
- **Decals**: Projected decals with their own decal materials, in five blend
modes: Paint, Multiply, Normal only, Emissive, and Accumulation. Each decal
has a priority, receiver groups, angle and depth fades, and optional height
blending. Decal masks use the same ARM layout as materials (R ambient occlusion,
G roughness, B metallness).
- **Decals**: Decals can change emission, ambient occlusion, and specular.
- **Decals**: Decals draw in every light mode: the raster G-buffer, Path Tracing
hits, Reference, Ray Tracing reflections and GI, mirrors, and glass.
- **Decals**: Attached decals that follow moving objects.
- **Decals**: Decals stream with their levels, load their textures async with mip
streaming, are baked into distant stand-ins, and are cooked into built games,
including decal materials that any cooked asset names (not only those placed in
cooked scenes).
- **Decals**: Runtime decals from scripts and from GPU effects, up to 4096 at
once, with optional saving in save games.
- **Decals**: Emissive decals light the scene in Path Tracing and Ray Tracing; they
glow in reflections and bounce light, and with "Casts light" on they are sampled as
quad lightst like emissive meshes (up to 256, grouped by area).
- **Accumulation**: A world accumulation volume for grime, soot, dust, wetness
(with puddles), snow, and ice. It can be painted in the Editor, written by
Accumulation decals, or driven by vertex colors, and is saved per level beside the
scene. Scripts can also read and write it.
- **Materials**: New vertex-color route "Accumulation": red adds grime, green soot,
blue dust, alpha wetness.
- **Editor**: Decal placement by click, stamp, and scatter, with gizmo and Inspector
controls.
- **Editor**: Tools > Accumulation Paint, with its own undo.
- **Editor**: Draw Modes "Decals" (decal density heat map) and "Accumulation" (false
color per chanel), and decale and accumulation cap counters.
- **Editor**: A reusable brush component with a Brush panel: tip size; angle,
roundness, flip, hardness, flow, spacing, scattering, streaks, build-up, and smoothing;
built-in and saved user presets with thumbnails; and a like stroke preview.
- **Editor**: Accumulation Paint uses the new brush: several channels per dab, Alt + mouse
wheel to resize, and Ctrl (or Object Lock) to keep a stroke on a single object.
- **Editor**: Brush texture tips (any decal texture or mask, with Leak, Drop, and Splatter
presets).
- **Editor**: Brush eraser: a Paint/Erase switch (X toggles, Shift erases for one stroke),
with it's own strength, on all or only the selected channels.

### Changed
- **Startup**: The AIR/mist shader job compiles its shaders on up to 8 threads,
longest first, using a list saved beside the shader cache. A fully cold start
(empty shader caches) lights up after about 101 s instead of 154 s, and the AIR
job on a normal start takes 0.22 s instead of 0.83 s.
- **Assets**: The asset registry is now schema 11, for the newly added decal material
type. Older registries still load.
- **Save games**: Save format version 3 stores decals per level. Version 2 saves still
load.

### Fixed
- The rendering configuration could stay at 100% forever when a scene without
AIR, mist, or haze was opened while the AIR shaders were still compiling.
- A streamed game with no scripts at its start crashed when its first level loaded,
in built games and in Editor Play.

## [0.5.1] - 2026-12-20
### Added
- **Built games**: Cooked mesh collision is stored with the game instead of
being built while levels load.
- **Diagnostics**: Timers for ever part of loading a level
(ENGINE_STREAMING_TELEMETRY=1).
- **Diagnostics**: GPU hang recorder (DRED) that also works in Release
builds (ENGINE_DIAG_DRED=1).
- **Diagnostics**: Ray tracing address check: each frame, no instance may name
freed memory and no visible object a released descriptor
(ENGINE_DIAG_TLAS_CHECK=1).
- **Diagnostics**: GPU memory release log, printed when the GPU stops
(ENGINE_DIAG_RELEASE_LOG=1), and an option to keep upload buffers alive
(ENGINE_DIAG_KEEP_UPLOADS=1).
- **Diagnostics**: Opacity micromap pass log (ENGINE_OMM_PASS_LOG=1);

### Removed
- **Path Tracing**: NRD REBLUR, RELAX, and Hybrid denoisers for Path Tracing,
with their settings and UI (Ray Tracing mode keeps NRD).
- **Path Tracing**: Mirror-chain x1 light walk (off by default), with
ENGINE_RESTIR_PT_MIRROR_X1 and it's Editor control.
- **Path Tracing**: Unused ReSTIR DI temporal and spatial reuse code.

### Changed
- **Streaming**: Two to four mesh batches are in flight at once, and a batch no
longer waits for the GPU before the next one starts. Levels in test worlds appear
in around 0.4 s instead of the previously recorded 6.45 s; in built games it's around
0.06 s instead of previously recorded 0.23 s.
- **Streaming**: New ray tracing geometry is limited by triangles per frame, and
the nearest levels load first.
- **Streaming**: A level's objects join the object tree in place instead of
rebuilding it.
- **Streaming**: Cheaper mesh and material lookups; each mesh in a batch is
checked once instead of up to three times per object.
- **Streaming**: Starting a level's commit and running its first batch no longer
happen in the same frame; the batch moves to the next frame when needed. Built games
now have 1-2 main-thread frames over 2 ms per run instead of 14-15.
- **Streaming**: Less main-thread work per streamed mesh batch. A batch's preparation
is split over two frames, a level's material files are read adn parsed on a worker
thread in the Editor, and mesh file handles are closed on their own thread. Main-thread
frames over 2 ms dropped from 26 to 16 in a test World and from 7 to 2 in a ligher one.
- **Scene loading**: Less main-thread work while loading and switching scenes. The
first unsaved changes check, opening a scene file (parsing and the ECS registry build),
building the hierarchy, freeing large documents, and writing Workspace.json run on
worker threads, and staged scenes warm up over several frames. The worse loading frame
on the largest test scene dropped from about 180 ms to about 100 ms.
- **Ray Tracing**: The scene structure is kept while levels stream in, and opacity
micromaps are prepared on worker threads.
- **Ray Tracing**: Memory for building new geometry is reused instead of created for
every mesh.
- **Ray Tracing**: When only some meshes' opacity micromaps or masked textures change,
the opacity pass revists only those meshes' instances instead of every instance.
- **Path Tracing**: Path Tracing now requires DLSS Ray Reconstruction. When
Ray Reconstruction is unavailable or fails, Ray Tracing renders instead and
the reason shows in the log, the DLSS readout and the lighting-mode UI
(ENGINE_RR_UNAVAILABLE=1 forces this).
- **Path Tracing**: Saved projects that name a former Path Tracing denoiser load
as Ray Reconstruction.
- **Play**: A level joining a running game is checked on its own instead of checking the
entire World again.
- **Haze**: Haze and mist are lit by the light measured in each cell of the haze volume
(haze light cache) instead of an indoor/outdoor switch, in Path Tracing and Ray Tracing.
Shaded places such as dense forests are now darker, as they should be.
- **Diagnostics**: Info and warning log lines are flushed right away, and waits for
the GPU, the Frame Generation present thread and first-use pipelines log a line
every 10 s.
- **Built Games**: Build Game ships nvngx_dlssd.dll with Path Tracing games, and
warns when it can't find it.

### Fixed
- Objects whose detail level changed while a batch was prepared could keep pointing
at the old geometry.
- A level load that was canceled or failed part-way left its objects in the
game session, so the next unload stopped the game ("A Play-time level unload left
the session inconsistent").
- Starting Play cleared the Editor's undo history.
- With the async split on, the AIR overlay and tone mapping did not draw.
- Mesh colliders, saves, and audio settings failed when on project was open;
cooked-level errors now show their reasons.
- Frames under the fixed frame clock were not repeatable: AIR, mist, haze,
fog dither, and GI probes now restart with the history reset.
- Ray Tracing mode hung the GPU with Mega Geometry enabled.
- Objects waying in the wind could keep one frame's sway in their ECS transform,
which Debug builds reported as an "ECS shadow mismatch".


## [0.5.0] - 2026-12-19
### Added
- **Streaming**: Local Levels load and unload while the game or Editor runs, by
distance to the camera or to a Streaming Source, with look-ahead, priorities and
a per-frame time budget.
- **Streaming**: Streaming controller with claims, a StreamingSource
component, distances and hysteresis, and a scheduler with IO, commit,
BLAS, upload, and VRAM budgets.
- **Streaming**: Streaming Crossing component: entering it's box loads the levels
in its Load list and unloads those in its Unload list, with prefetch.
- **Streaming**: Levels only appear once their meshes, textures, and shader
pipelines are ready; pipelines are warmed up from each level's manifest so
reveals never compile pipelines.
- **Streaming**: Per-level environment: sky, fog, and exposure, with an opt-in
per-level sky that blends in and out.
- **Streaming**: One baked stand-in mesh (HLOD) per level, shown while the
level is not loaded.
- **Streaming**: Streaming overlay and panel.
- **Scripting**: Manual level API with AngelScript bindings: load, unload, wait for
and query levels, teleport, show a loading screen.
- **Scripting**: Level lifecycle events, spawn and destroy of objects and lights in
a chosen level, contact/trigger callbacks and EntityRef in scripts.
- **Gameplay**: Play in a streamed World in the Editor; physics, scripts, sounds,
and touch events follow the levels.
- **Audio**: Per-level audio; level sound geometry is built on worker threads.
- **Physics**: Cooked static mesh colliders and convex hulls for dynamic
bodies, cooked on worker threads and cached, with Inspector controls and
viewport outlines.
- **Physics**: Cooked acoustic geometry.
- **Editor**: Level > World window: stream by distance, start levels, stream
around the camera, level states, show bounds, keep loaded, bake,
level settings.
- **Editor**: World map, split a level into a grid, Move to Level with reference fix-up,
World reference index, undo for these, and additional warning windows.
- **Editor**: A level selected in the Hierarchy shows its streaming settings in
the Inspector.
- **Editor**: Streaming Crossings are drawn as labelled boxes.
- **Bakes**: World Bake Manager; one voxel bake across all levels of a World, re-baking
only changed regions.
- **Packaged games**: Build Game support for streamed Worlds: per-level
manifests and pak sets, live load and unload, spawns, a loading bar, pre-baked
weather state; large archives are split into several files.
- **Save games**: Per-level records of moved, turned, destroyed, and spawned
objects; Save State component (Save, Session, or Reset per object);
script variables per game, level, or object; save and load slots; weather
state included.
- **IO**: DirectStorage 1.4 backend for archive, mesh cache and texture cache
reads (zstd paks kept, plain reads as fallback), with a priority scheduler.
- **IO**: Partial mip reads (only the mip needed at that moment instead of the
entire chain) and coarse-first texture loads; a texture used by several levels
is loaded once.
- **Rendering**: uint material-row channel in the G-buffer.

### Changed
- **Memory**: Material table slots are freed when the warm cache evicts a
material and re-admitted when its level returns.
- **Memory**: Render slots, object slots, and ids grow and are reused
dynamically; loading a level no longer rebuilds all scene GPU resources.
- **Memory**: Cloud and weather GPU memory is counted in the budgeting
service.
- **Rendering**: Reverse depth (reverse-Z); new cameras have a 20 km far plane
instead of 1 km.
- **Rendering**: Lighting history is kept when levels load and unload; only the
area near changed geometry restarts.
- **Rendering**: Grid-based light picking now also runs in scenes with few lights.
- **Rendering**: Glass-only meshes are left out of the opacity micromap cache.
- **Exposure**: Auto exposure eases off the sun anchor when a camera daylight
probe finds the camera indoors.
- **Exposure**: Path Tracing and Ray Tracing meter exposure on the finished,
denoised picture.
- **Gameplay**: World-owned bodies freeze over levels that aren't active; out-of-bounds
warning for level bodies.
- **Simulation**: The AIR simulation uses active levels only and does not restart
when a level loads or unloads.
- **Performance**: Mesh preparation, file checks, micromap writes, and displaced
uploads no longer hold up the main thread.
- **Performance**: Firmament jobs are split and give up their worker threads
while levels load.
- **Editor**: Stream by distance and start levels are World settings; older Worlds
and crossings are converted on load.
- **Editor**: Sky window starts closed.

### Fixed
- Glass reflections added daylight to all reflections without considering occlusion.
- Debug builds aborted in Ray Tracing mode (GI denoiser frame counter).
- Automated runs showed error dialogs and overwrote Editor preferences.
- Create Empty Object, child objects, and Thread sets failed in a World ("id
belongs to no level of the World").
- Undo history was lost when Thread sets grew their first threads.
- Daylight haze and mist were lit by the sky inside rooms.
- Built games started up to 3.5 EV too dark.
- Light, collider, camera, and wind wireframes were hidden in Worlds.
- The gizmo did not work on parented objects and objects in a level.
- Duplicate in a World hung the Editor.
- Play in a World started with the viewport hidden.