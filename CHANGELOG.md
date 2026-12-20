# Changelog
All notable changes will be documented in this file.

The format of this changelog is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/)
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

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