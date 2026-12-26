# Changelog
All notable changes will be documented in this file.

The format of this changelog is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/)
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.9.0] - 2026-12-26

### Added
- **Editor**: When a material base an abledo texture, its base color swatch opens
a picker with a None button that sets the tint to white, so the texture shows as
it is. (1, 1, 1) performed this before, but this makes it a bit more clear.
- **Editor**: Asset Browser type filter and project-wide search.
- **Editor**: Scripts can be renamed and moved from the Asset Browser.
- **Editor**: "Clean up missing assets..." removes stray .meta files and Missing
records, only after you confirm, and keeps a backup.
- **Editor**: Per-mesh UV tiling: each material slot in the Mesh tab has a default
tiling/offset (saved in the mesh's .meta), and the Inspector's new "UV Tiling"
section overrides it per object and per solot, with a reset arrow and undo. Build
Game and Local Level stand-ins include the tiled objects.
- **Editor**: Engine Cube and Sphere objects have "UVs follow object size" (on by
default) and "Texture size (m)" (default 1), so scaled primitives tile at real-world
size.
- **Editor**: Tools > Migrate UV Tiling... moves old material tiling onto scene objects
(undoable, with file backups).
- **Editor**: Substance asset tab with a full studio preview (rate, size, spread,
crosswind, temperatures), Matter Inspector sections with live counters, Matter
Emitter viewport icons, Matter Draw Modes (count, overdraw, tier, activity, collision,
embers), and a Budgets panel that warns at 80% and counts refused spawns. Matter runs
in Edit mode and follows Pause.
- **Editor**: Ctrl+right-click in the viewport opens a Create menu with the same
entries as the Hierarchy's "+" menu. The new object is placed on the first surface
under the cursor: primitives rest on it, lights go 0.5 m above it, and cameras go at
eye height.
- **Assets**: Assets in any folder. Materials, meshes, textures, decal and acoustic
materials, scenes, and scripts can live anywhere in the project except Engine's own
folders.
- **Assets**: A .meta sidecar file beside ever asset holds its GUID and import settings
(hidden in the Editor). The first open of an existing project migrates it once, adding
.meta files and keeping backups under Cahce/AssetMeta.
- **Assets**: The project is scanned on open, and files moved, renamed, or added outside
the Editor are tracked live. A file moved with the Editor closed and without its .meta
relinks automatically when exactly one file has identical contents.
- **Matter**: A GPU particle system for physical substances, sharing one particle pool
(Project Settings > Matter > Global particle pool, 64k to 1M, default 262,144, with
its GPU memory shown) with per-volume and per-emitter caps up to the pool size and
importance eviction (off screen first, glowing particles kept). It runs only when
a Matter Volume exists.
- **Matter**: Substance asset with physical presets (water, ice, dust, soot, sand/grit,
ember, ash, spark, steam, and more), convering density, shape and drag, phase changes,
burning, lift, aerosol size, and look, including non-physical "Readability" and
"Background contrast" sliders (0 by default) that keep small particles and rain
visible, and "Glow brightness" (1 = physical by default) that brightens embers
and spark glow and the light they cast.
- **Matter**: Matter Volume and Matter Emitter components (point, box, and sphere
emitters) with radius range, aerosol mass rate (mg/s), a cloud density limit so still
air settles into a steady haze, two-way air coupling, air heating, fold and fade
distances, and "Evict oldest at cap" (replace the oldest particles instead of refusing
new ones). A Matter Surface component sets a surface temperature for condensation.
- **Matter**: Particle physics: drag from the Stokes to the Newton regime with shape
factors, buoyancy, turbulence, and substeps; evaporation, freezing, melting, and
cooling; embers burn to ash and sparks burn out. Particles collide with the scene
and bounce, stick, slide, drip, or shatter into splashes. Volumes run at lower rates
when small or off screen, and distant emitters spawn clusters.
- **Matter**: AIR coupling: particles ride AIR's wind; fine aerosols fold into AIR
mist and unfold back into droplets where mist is dense, with glint motes in litmist;
two-way emitters push and heat the air, and steam travels as puffs that fold into mist.
- **Matter**: Particle rendering: lit sprites with indoor fill light, streaks from
each particle's own velocity, flakes, blackbody glow, and a minimum on-screen size.
Under DLSS/Ray Reconstruction, particles draw after upscaling so small grains survive,
and particles behind glass draw before it so glass refracts them. Up to 64 clustered
ember lights light the scene in every lighting mode.
- **Matter**: Surface effects in game sessions: dust, soot, wetness, snow, and ice
deposit into accumulation, with scorch marks and drip trails; wind lifts settled
dust and snow; condensation and beading on cold surfaces.
- **Matter**: Impact audio: impacts are grouped into 2 m cells to drive FMOD loops,
plus one-shots for the biggest hits (placeholder events; sound banks still needed).
- **Weather**: Camera-following rain and snow from the Weather Field (or an authored
volume), with realistic drop sizes and fall speeds and wet snow near 0 °C. A shelter
grid keeps rain out of rooms and leaves dry bands under overhangs, and rain splashes,
wet surfaces, makes sound, and snow settles.
- **Scripting**: AngelScript Matter API: Matter.SpawnBurst, SetEmitterRate,
SetVolumeEnabled, EmitFromImpact, GetVolumeCount, and OnMatterImpact.
- **AIR**: Water in the air: AIR tracks water vapor and liquid water, with condensation,
evaporation, and latent heat. The Air environment gains Humidity / Relative humidity,
liquid water renders as white fog, and Matter water substances and Mist Emitters (new
Substance slot, Water phase) feed it. New relative humidity, dew point, and liquid water
overlays.
- **AIR**: Surface condensation: cold surfaces (Matter Surface, with a new Thermal mass
setting) collect a water film that becomes wetness in game sessions, and wet surfaces
dry by evaporation. New Surface temperature and Condensing overlays.
- **AIR**: Billows detail mode for AIR mist: dense stream breaks into lobes while thin
haze stays soft.
- **Sky**: Directional Lights have a new "Celestial Body" section in the Inspector, with
Affects Atmosphere, Angular Diameter, and surface and glow settings. Suns can be up to 20°
in radius, and a sun larger than 1° lights the sky from its whole disk, so a setting sun
fades smoothly.
- **Sky**: Sun and moon surface textures, with Limb Darkening, Rotation, Spin, and flipbook
animation. Disk brightness is normalized, so scene lighting is unchagned. Build Game includes
these textures.
- **Sky**: Sun glow, with Glow Intensity, Radius, Falloff, and an optional Glow Texture. The
glow shows around the disk and adds light to the scene through the sky.
- **Sky**: Custom Planet sky has a Sky Color picker (Linear sRGB, Display P3, or Rec.2020)
and Thickness, which sets the air's color for you.

### Removed
- **Path Tracing**: The opt-in expiramental wavefront path added in 0.7.0. The
original path is the only one again, since it ultimately measured faster.

### Changed
- **Assets**: Assets.registry.json is now a rebuildable cache (registry schema 12).
- **Assets**: Missing assets keep their references and show "Missing: <name>" until
the file returns. Before, they were unregistered and every reference to them was
cleared.
- **Editor**: One shared picker for texture slots, material slots, decal and acoustic
materials, and scripts. It lists every asset of that type from every folder, with search,
a Folder column, and an option to narrow to one folder.
- **Editor**: Mesh import goes to the folder you drop on, and Visual Materials can be
created in any folder. The rule that materials must stay in the Materials folder is gone.
- **Editor**: Every Inspector-style panel (the Inspector, asset tabs, Project seettings,
Build Game, and Rendering Settings) now uses the material inspector's layout: labels in a
left column, volues stretched to fill the panel.
- **Editor**: Text no longer runs off panels. Long labels, names, paths, button text,
headers, and dropdown values end in "..." and show the full text on hover.
- **Path Tracing**: Direct light sampling now loads each light's data at the same time as
its index lookup, instead of after it. Same image; about 0.3 ms faster in test scenes.
- **Path Tracing**: Paths that start on a diffuse surface now reach the SHaRC radiance cache
at the first bounce hit instead of tracing a second bounce. Glossy and mirror-like surfaces
still trace both bounces. About 0.9-1.2 ms faster in tests scenes; the image is about 0.5%-1%
brighter, with slightly less noise.
- **Materials**: UV tiling and offset moved off materials and onto meshes and objects. Materials
no longer have Tiling/Offset; tiling values in older .material files still render and show
as a read-oly legacy row.
- **AIR**: Air Motor status shows how many air cells a motor drives, and warms when it drives
none.
- **AIR**: The AIR window shows "Buoyancy:active" only when buoyancy is actually applied, and
greys out Ambient wind and gust controls on a Local Level whose wind override is off.
- **AIR**: Mist lighting: ambient light comes from an absolute light cache, so mist looks the
same indoors and out, with a new Ambient multiplier. A new "Multiple scattering" setting adds
multiple-scattering octabes, and lamps cast shadows in mist on Path Tracing frames.
- **Streaming**: Matter joins the level reveal gate, and particles fold into mist or die when
their level unloads. Matter Volumes are per session by default, with a per-volume Save option
(save format 4; older saves still load).
- **Sky**: The sky's Ozone section is now "Abosrber", with any Absorbed Color and Density, in
every sky model.

### Fixed
- Ctrl+S on an asset tab tried to save the level and showed the "finish pending edits" popup.
It now saves the tab in front: the level on the Level tab, the material, or substance on its tab.
- Heated air only rose when a heated mist emitter warmed it. Buoyancy now applies whenever
any heat source warms the air.
- Thin Direcitonal and Cylinder Air Motors could miss every air cell and silently do nothing.
Motors now push each cell by how much of it they cover, so small motors always work (large
motors push about 2% more at their edges).
- The part of a sun or moon disk below the horizon now hides behind the planet.

## [0.8.0] - 2026-12-23

### Added
- **Editor**: Asset editor tabs under the menu bar. The Level tab comes first;
double-clicking a material or mesh in the Asset Browser (or right click > Open)
opens it in its own tab. An asset tab replaces the Hierarchy, viewport, and
Inspector, while the Asset Browser stays. * marks unsaved changes; x, middle click,
or Ctrl+W closes a tab; Ctrl+Tab and Ctrl+Shift+Tab switches tabs. Open tabs are
remembered per project.
- **Editor**: Material tab with a preview viewport: Lit, Unlit, Wireframe, and
Shaded Wireframe; Studio and Sky lighting; sphere, cube, plane, cylinder, or a
dragged-in mesh; ground plane; stats overlay; orbit camera (F frames, double-click
resets).
- **Editor**: Mesh tab with a viewport (LOD picker, bounds, normals, UV overlay, stats)
and Details section for Info, Material slots, Import, Levels of detail, and Wind.
- **Editor**: Per-mesh default materials: drag a material onto a slot in the mesh
tab, and new placements of that mesh start with it. Objects already placed keep their
materials.
- **Editor**: The Editor watches the project folder, so files changed outside the Editor
refresh their thumbnails (and reload scripts) within about a second. The old 1 s thumbnail
poll and 60 s background re-hash are gone.
- **Editor**: Full view in material and mesh tabs: the asset is shown in the real renderer,
in the project's lighting mode with its sky, haze, and wind, in a scene of its own.
The level stays loaded behind it and comes back exactly as it was. Tabs show the Fast view
while Full prepares and during Game Play.
- **Editor**: Asset preview lighting presets: Studio (rectangle Area Light softboxes),
Project sky (with a time-of-day slider), and Level environment. There are also a haze
toggle with a density slider, and a wind toggle with strength (0-2x) and direction
sliders.
- **Decals**: Paint canvases for fine brush paint. Brushes under 25 cm radius paint
into hidden 1 m tiles at 2 mm detail, one face only, so thin surfaces such as
glass no longer get paint on both sides using canvases. The brush panel has a new
Storage section (Auto / Canvas / Volume). Auto picks by brush size. Erase always
clears canvas paint, and scenes without canvases cost nothing extra. Canvases are
saved in the scene's .accumulation file (older files still load) and cooked into
packaged games.
- **Lighting**: Area Lights, a new light type with Rectangle (width/height) and Disk
(diameter) shapes. Brightness is set in lumens (nits shown read-only) with two-sided,
Spread, four barn doors (each with its own angle and length, Rectangle only), and a
source texture. Size can be set in the Inspector or dragged with viewport handles. Found
in the create menu, with a wireframe outline, facing arrows, and flaps in the viewport.
Area Lights are saved in scenes (only non-default fields, so existing scenes are unchanged)
and in cooked levels; the old v1 cooked scene format refuses them with a clear error.
- **Lighting**: In Path Tracing, Area Lights are sampled exactly and the panel itself is
visible to the camera, mirrors, and glass.
- **Lighting**: In Ray Tracing mode, Area Lights use LTC shading per material layer,
with ray traced soft shadows for every Area Light at a fixed cost (one shadow ray per
pixel), and panels show up in ray traced reflections. Glass, mist/haze, GI, and probes
light them as a point light with a cosine lobe.
- **Build**: A "Check every file" checkbox in Build Game window, which skips saved
fingerprints and hashes everything; used primarily for end of development builds
to ensure file safety.
- **Assets**: Uncompressed DDS textures, such as Substance Designer's 16-bit RGBA and
R16 exports, now import, keeping their stored values, and are compressed on import like
PNG. Block-compressed DDS still loads as stored. Material details and the texture
import Inspector show a DDS texture's real size, channels, and bit depth.

### Changed
- **Editor**: Material Details reorganized into collapsible categories, with each
texture beside its value, a property search, reset-to-default arrows, and a pinned
header showing the save state. The Inspector uses the same panel, and the Inspector
and a material tab edit the same working copy.
- **Editor**: The Mesh Import Units dialog is gone; right click > Import Units now
opens the mesh's tab at its Import section.
- **Editor**: The Accumulation Paint window is smaller, and its stroke preview is a
thin strip.
- **Editor**: Faster thumbnails. Material thumbnails are prepared on a background thread
with textures capped at 512 px (saved ones re-render once, looking nearly identical); mesh
thumbnails use two workers and read the prepared mesh cache before re-importing the source;
thumbnail work on the main thread is capped at 0.5 ms per frame.
- **Editor**: File fingerprints are saved per project and reused while a file's size and
modified time are unchanged, so thumbnails no longer re-hash every texture and mesh each
session.
- **Editor**: The Asset Browser draws only visible rows, and large selections are faster
(hierarcy, viewport icons, streaming overlays, and gizmo);
- **Editor**: Opening a project no longer re-reads or re-hashes .scene files whose size
and modified time haven't changed since the last scan.
- **Editor**: Mesh tabs show each material slot with its default material in the Full view;
in the Fast view, clicking a slot shows that slot's material and textures, with the rest
in grey.
- **Assets**: Mesh entries in the asset registry can hold default slot materials. Older
registries still load (no schema change). 
- **Decals**: The smallest brush size is now 2 mm (was 6.25 cm). The size slider shows
3 decimals, and the readout shows millimeters below 10 cm.
- **Decals**: Painting is stronger and more responsive: default flow is 0.5 (was 0.35),
each dab lays about a third more paint, and holding the brush still keeps adding paint
while Build-up is on.
- **Build**: Build Game reuses a saved fingerprint for meshes and textures only when
Windows shows the file unchanged (same file ID, size, modified time, and NTFS change
journal number or change time). Network, FAT, and exFAT drives still hash every file.
Each texture is now hashed once per build instead of once per material slot that uses it.
- **Assets**: Texture import limits raised to 256 MiB per source file and 1 GiB budget, so
4K 16-bit PNGs now import.
- **Decals**: The packaged game limit for accumulation paint is raised from 72 MB to 200 MB.

### Fixed
- Brushes lagged in large scenes. The brush raycast tested every triangle of ever mesh
each frame; it now uses a cached lookup tree per mesh.
- Fast brush strokes left gaps; dabs are now laid along the whole path.
- Some decals went missing along 1 m cell edges next to a sparse cell, sometimes showing
as a thin light line.
- Crash (D3D12 device error, exit 2170) when a Ray Tracing frame that created the NRD
denoisers was followed directly by a Path Tracing frame. The denoisers were released
while the GPU was still using them.
- Replacing the environment while Path Tracing resources were loaded could run out of
render-target descriptors (heap raised from 256 go 512).
- SHaRC no longer allocates its 56 MiB cache when the path tracer is unavailable.
- Importing PNG, JPG, and TGA textures in the Editor always failed, because every
non-HDR file was checked as DDS.
- Materials set to "Geometry with parallax fallback" on scaled objects were lit
from the wrong height. The relief height was multiplied by the object's largest scale,
so lighting rays could start meters above the surface and pick up light that shouldn't
reach it. Heights are now in plain meters.
- Only about half the material and mesh thumbnails showed in the Asset Browser; the rest
queued and cycled. Up to 512 material and 256 mesh thumbnails now stay loaded (was 32).
- Clicking a material froze the Editor for a couple of seconds. The preview now shows at
once, and its textures load on a background thread (up to 1024 px) and appear as they arrive.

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
quad lights like emissive meshes (up to 256, grouped by area).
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