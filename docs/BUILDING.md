# Building from source

Players do not need this: the finished VPK is on the Releases page.

## Requirements

- Linux, or Windows with WSL
- [VitaSDK](https://vitasdk.org), with `VITASDK` set to its folder
- CMake 3.16 or newer, Ninja and Python 3

`vita/scripts/wsl_install_vitasdk.sh` installs VitaSDK on Arch Linux.

## Build

```bash
bash vita/scripts/wsl_build_game.sh
```

The result is `build/vita/area51_game.vpk`. The log is `build/vita/game_build.log`.

`VITA_RELEASE` is on by default: the engine's retail configuration, without asserts, debug menu, memory
tracking, profiling or test switches. `wsl_build_game.sh dev` turns those on and builds in
`build/vita-dev`. Development builds are slower and only useful for debugging.

Shaders are translated from the original Xbox shader source and compiled on the console, so no shader
compiler is needed on the PC.

## Layout

| Path | Contents |
|---|---|
| `vita/` | Platform layer, build files, LiveArea |
| `Support/Render/vita_*` | Renderer |
| `xCore/Entropy/Vita/` | Engine layer: display, frame pacing, 2D drawing, textures, input |
| `Apps/`, `Support/`, `xCore/`, `MiscUtils/` | Original game and engine source |
| `tools/` | Preparation of the player's own game files |
| `docs/` | Documentation |
