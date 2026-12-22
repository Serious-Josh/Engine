# Engine
Engine is an in development game engine. The goal is to make an actually usable engine with as advanced features as is fun to experiment with and implement.

## Direction
The current direction of Engine is a primarily systems driven game development engine, rather than an authored pipeline.

The development pipeline is centered around establishing properties and features of assets, then allowing Engine to utilize those in it's simulations.

## WYSIWYG
A fundamental principle for Engine is 'what you see is what you get' (WYSIWYG). Any view/performance you see should be equal universally within the editor and within any published product. If it runs bad in the editor, it'll run bad in game and vise-versa.

Developers are encouraged to set in editor settings according to actual player conditions for proper parity, and are discouraged from lowering them while development.

## Features
- Deferrer Rendering
- Bindless Texturing
- PBR
    - Fully OpenPBR Compliant
- Ray Tracing and Path Tracing (ReSTIR-PT + SHARC)
- GPU-Driven Adaptive Displacement
- Box3D Physics Integration
- AngelScript Integration
- FMOD Audio Engine
    - SteamAudio Support
- Local wind System (AIR)
    - Pressure
    - Temperature Driven Buoyancy
- Emergent Weather System (Firmament)
    - Global atmospheric simulation
    - Drives weather/seasons
    - Global/regional/local weather generation

### AI Disclaimer
This project is AI assisted with programming and testing; AI is not involved in direction or design.