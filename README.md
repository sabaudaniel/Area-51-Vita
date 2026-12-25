<p align="center">
  <img src="assets/area51_banner.png" alt="Area 51" width="600">
</p>

<p align="center"><i>The conspiracy is no longer a theory.</i></p>

# Area 51 Vita

<p align="center">
  <img src="assets/screenshot1.png" alt="Area 51 Vita gameplay: a mutant attacks in Hangar 06" width="640">
</p>

Native PS Vita port of **Area 51** (Midway, 2005), based on the
[source code released by ProjectDreamland](https://github.com/ProjectDreamland/area51).

The original game code runs natively on the Vita, with a new platform layer and renderer written for its
hardware. It is not an emulator. **No game data is included:** you need your own copy of the game.

## Features

- **Full engine conversion.** Midway Austin's Entropy engine was made for PS2, Xbox and PC. This port adds
  the Vita as a new platform: graphics, sound, input, files, saves and threading.
- **New renderer.** The Xbox Direct3D 8 renderer, rewritten for the Vita's own graphics API, sceGxm, at the
  native 960×544.
- **60 FPS**, with an optional 30 FPS cap. Expect some slowdown in heavy fights.
- **The original Xbox effects:** per-pixel lighting, reflections, dynamic shadows, detail maps, fog, heat
  shimmer, glow, cloth and the mutant vision modes.
- **Full stereo sound**, with music, speech and all cutscenes.
- **Remastered controls** for the Vita, with a toggle for the original button layout.
- **Built for the Vita's four cores:** separate render, effects and sound threads, enemy animation in NEON
  vector maths, and faster AI and collision checks.
- **Bug fixes** for ragdolls, disappearing bodies, jumping on ramps, the scanner and more.
- **Campaign saves**, and a custom LiveArea.

Curious how it works? See [How the port works](docs/TECHNICAL.md).

## The game

You are Ethan Cole, a HAZMAT specialist sent into Area 51 when a viral outbreak locks the base down. What
waits below involves the Greys, the Illuminati and a certain Moon landing.

- The voice cast features **David Duchovny**, **Powers Boothe** and **Marilyn Manson**.
- The **United States Air Force** later sponsored a
  [free release of the PC version](https://techraptor.net/gaming/news/2005-area-51-game-restored-for-modern-pcs).
  The real Area 51 is an Air Force facility. Make of that what you will. 👀

> **For the Vita community:** there is an easter egg hidden in this release.

## Controls

| Vita | Action |
|---|---|
| Left stick / right stick | Move / look |
| Cross | Jump |
| Square | Use, reload |
| R | Fire |
| L | Aim down sights |
| Touch, top left | Flashlight (L2) |
| Touch, top right | Grenade (R2) |
| Touch, bottom left | Crouch (L3) |
| Touch, bottom right | Melee (R3) |
| Start | Pause |

The touch areas are the corners of the front screen. To use the scanner, hold R on the target for two
seconds.

**Port Settings**, in the main menu's settings and in the pause menu, has the frame rate cap, toggle or hold
to aim, and Remastered Controls. Turn the last one off for the original layout: jump on L, aim on the top
right corner, use and reload on Cross, grenade on Square.

## Requirements

- A PS Vita that runs homebrew, and about 2.5 GB free on `ux0:`. Developed and tested on a PCH-1103 with
  firmware 3.65.
- **Your own Xbox (USA) disc image of Area 51.** Other regions are untested.
- *Optional:* your own PS2 (USA) disc image, for the PlayStation button icons. Without it they are blank.
- A PC with [Python 3.8 or newer](https://www.python.org/downloads/), and [FFmpeg](https://ffmpeg.org/download.html)
  for the cutscenes.

| Plugin or file | | Purpose |
|---|---|---|
| [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) | **Required** | Unlocks the fourth CPU core |
| `libshacccg.suprx` | **Required** | Compiles shaders ([how to extract it](https://samilops2.gitbook.io/vita-troubleshooting-guide/shader-compiler/extract-libshacccg.suprx)) |
| [PSVshell](https://github.com/Electry/PSVshell) or [PSVshellPlus](https://github.com/GrapheneCt/PSVshellPlus) | **Highly recommended** | 500 MHz CPU, for smoother fights |

## How to install

1. Install the plugins above. CapUnlocker goes under `*KERNEL` in your taiHEN `config.txt`. Reboot.
2. Download `Area51-Vita.vpk` and `Area51-Vita-Data.zip` from the **Releases** tab. Install the VPK with
   VitaShell and extract the zip on your PC.
3. For the cutscenes, put `ffmpeg.exe` in the extracted `setup` folder, or have FFmpeg on your PATH.
4. Drag your Xbox disc image onto `setup\setup.cmd`. If you have the PS2 image, select both and drag them
   together. This prepares the game files, the button icons and the cutscenes.
5. Copy the `data` folder to `ux0:` and merge it with yours, so that you have:

```text
ux0:data/area51/game/BOOT.DFS       and the other game files, with the AUDIO and LEVELS folders
ux0:data/area51/movies/             the converted cutscenes
ux0:data/area51/shadercache/pack.bin
```

6. Start the game from the LiveArea.

<details>
<summary><b>macOS, Linux, or a different cutscene language</b></summary>

<br>

Run the script yourself from the extracted folder. `--lang` is the cutscene language: 0 English, 1 French,
2 German, 3 Italian, 4 Spanish.

```bash
python3 setup/prepare_data.py "Area 51 (USA).iso" --ps2 "Area 51 PS2 (USA).iso" --lang 0
```

</details>

<details>
<summary><b>Check your disc images (hashes)</b></summary>

<br>

| Image | Size in bytes | CRC32 | SHA-1 |
|---|---|---|---|
| Xbox (USA), XISO, used for this port | 4168024064 | `ec25ecbd` | `cabb73416ed65af91deaf16eb45f1e51414ab074` |
| Xbox (USA), full Redump image, not tested | 7825162240 | `477ab1b8` | `af613c7516b037afce2f0b98cd4ba4837e6c1df8` |
| PS2 (USA), SLUS-20595 | 3504472064 | `b3a91f6f` | `7eab4ce035d517d785dd3ae26fe465b827436ce4` |

The hash of an Xbox XISO depends on the tool that made it, so a good image can differ. In that case, compare
the extracted files:

| File | SHA-1 |
|---|---|
| `default.xbe` | `5916374c6b8fb71cd2f9d88490eeb3216b23608e` |
| `BOOT.000` | `7013fed352716555d5e37d98767afe1776a64a1c` |
| `COMMON.000` | `d6b94c23d2e91ef25f114c253c91e7594e794418` |
| `PRELOAD.000` | `2c58794f17d4ce3d3fd0596d80183ed7a5b6965c` |
| `STRINGS.000` | `4df09b2ac58bd1fcbb5368bd9c2d7db1969a6292` |

Windows PowerShell: `Get-FileHash "Area 51 (USA).iso" -Algorithm SHA1`

</details>

## Performance and first start

- **Shader cache.** The game compiles its shaders on your Vita and stores them, so each one is only built
  once. A first start without a cache can take a few minutes. The data download includes a prepared cache that
  shortens this and avoids most of the stutter. If the first start still pauses, please let it finish.
- **Overclocking is highly recommended.** The game raises the clocks to 444 MHz CPU and 222 MHz GPU by
  itself. For the smoothest fights, set the CPU to 500 MHz with PSVshell.

<details>
<summary><b>Advanced settings</b></summary>

<br>

Optional lines in `ux0:data/area51/config.ini`, read when the game starts:

| Setting | Default | Meaning |
|---|---|---|
| `FPSCap` | `60` | `30` or `60`, also in Port Settings |
| `AimHold` | `0` | `0` toggle, `1` hold to aim, also in Port Settings. The sniper rifle always toggles |
| `RemasteredControls` | `1` | `0` for the original buttons, also in Port Settings |
| `Overclock` | `1` | `0` leaves the clocks alone |
| `MSAA` | `0` | Anti-aliasing: `2` or `4`, costs GPU time |
| `Shadows` | `1` | `0` turns dynamic shadows off |
| `PointLightPixel` | `1` | `0` uses simpler lighting for shots and explosions, which is faster |
| `SpriteLowRes` | `1` | `0` always draws heavy smoke and fire at full resolution |
| `DetailFade` | `900` | Distance over which surface detail fades out |
| `MovieGain` | `200` | Cutscene volume in percent, `100` is the original |

Saves are in `ux0:data/area51/save/`.

</details>

## Known issues

- Heavy fights can drop below 60 FPS.
- Split Screen and Online are not available yet, but are planned for the future.
- There are no subtitles. The original game has no text for its speech.

## Help test the port

This port is a Christmas 2026 gift to the Vita community, and it will keep getting fixes and optimisations.
Playtesters are very welcome. If something goes wrong, please open an [issue](../../issues) with:

- the level, and what you were doing
- your Vita model, firmware and plugins
- `ux0:data/area51/log.txt`, copied **before** you start the game again
- after a crash, the newest `psp2core` file from `ux0:data/`

## Changelog

### v1.0

- First public release.

## Credits

- **Midway Studios Austin**, formerly Inevitable Entertainment, for *Area 51* and the Entropy engine, and
  **Midway** for publishing it.
- **[ProjectDreamland](https://github.com/ProjectDreamland/area51)** and its contributors (Source2Spy,
  andrewmd5, GirianSeed, ugozapad), for publishing and restoring the source code. This port would not exist
  without them.
- The **[VitaSDK](https://vitasdk.org)** contributors, for the toolchain.
- **GrapheneCt** for CapUnlocker and PSVshellPlus, **Electry** for PSVshell, **TheOfficialFloW** for
  VitaShell, **Team molecule** for HENkaku, taiHEN and Ensō, and **xyzz** for vita-parse-core.
- [Vita Development Wiki](https://wiki.henkaku.xyz),
  [Rodrigo Copetti](https://www.copetti.org/writings/consoles/playstation-vita/) and
  [Redump](http://redump.org), for documentation and disc checksums.

### AI assistance

This port was made with the help of Anthropic's Claude. AI-written code was directed, configured and tested
by the developer. Features were play-tested on a real Vita, using the engine's full logging and debugging
tools.

## License and distribution

The new code and documentation of this port are under the [MIT License](LICENSE). It does not cover the
original game source, third-party components or the artwork, which remain with their respective owners. The
upstream source release carries no license. Details are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

To build the port yourself, see [Building from source](docs/BUILDING.md).

This is an unofficial, non-commercial fan project. It is not affiliated with or endorsed by Midway, its
successors, Sony or Microsoft. *Area 51* and all trademarks belong to their respective owners. Please do not ask for or share game files here.
