# How the port works

*Area 51* runs on **Entropy**, Midway Austin's own engine. It was written in C++ for the PlayStation 2,
Xbox and PC, with a common core and a separate layer for each platform. This port adds the Vita as a new
platform. The game logic, AI, physics and scripts are the original code, compiled natively for the
Vita's ARM processor. Nothing is emulated.

## What was converted

| Part of the engine | Original (Xbox) | Vita |
|---|---|---|
| Graphics | Direct3D 8 | sceGxm, 960×544 |
| Shaders | NV2A vertex and pixel shader assembly | Translated to Cg at run time, compiled on the console and cached |
| Textures | DXT, linear and 8-bit formats | Read directly by the GPU, without conversion |
| Sound | DirectSound hardware voices | Software mixer: ADPCM voices, streams, pitch, limiter, stereo output |
| Movies | Bink | H.264 and AAC through the Vita's hardware decoder |
| Input | Xbox and PS2 pads | Buttons, sticks and front touch corners |
| Files, saves, threads, memory | Xbox kernel | Vita system calls |

## Optimisations for the Vita

**CPU**
- Rendering runs on its own thread and overlaps the next frame's game logic.
- Effects, visible surfaces and shadow casters are prepared on a worker thread. Sound is mixed on its own core.
- Bone poses are computed with NEON vector maths, four bones at a time, and the animation cache is larger.
- Enemies that are out of view think and move at half rate.
- Collision queries are cheaper, and repeated draw state is filtered out.
- Release builds contain no asserts, debug menu, profiling or memory tracking.

**GPU**
- Lighting from shots, explosions and lamps is per pixel, in the same pass as the surface.
- Very heavy smoke and fire is drawn at half resolution.
- Glow, blur and shadow passes are combined or reused where the picture stays the same.
- The depth buffer is in video memory, which makes split passes cheaper.

**Fixes to the original behaviour**
- Bodies in scripted scenes stay where the story needs them, and other bodies do not fade too early.
- Ragdolls after explosions, jumping on ramps and the scanner work reliably at 60 FPS.

## Shader cache

Compiled shaders are kept in `ux0:data/area51/shadercache/pack.bin`. Each is identified by a hash of its
own source, so a cache from another console works, and a shader that has changed is simply compiled again.
The release includes a prepared cache. New shaders compile in the background while a simpler version is
drawn, and are saved for the next launch.
