# Third-party notices

The [MIT license](LICENSE) covers **only the original work of this port**. It does not relicense the
original game, its engine, its artwork or any third-party component. Each keeps its own owner and terms.

## 1. New work, under the MIT license

- `vita/` (except the artwork in `vita/sce_sys/`), `tools/`, `docs/`
- every file with `vita` in its name below `Support/` and `xCore/`, and `xCore/Entropy/Vita/`
- `Support/Dialogs/dlg_PortSettings.*`
- the changes marked `TARGET_VITA` in the original source files

Parts of these files re-implement or adapt interfaces and code of the original engine. The MIT license
applies to the new contributions in them, not to anything that originates from the original source.

## 2. The original game source

Everything else below `Apps/`, `Support/`, `xCore/` and `MiscUtils/`.

- Copyright © 2002-2005 Inevitable Entertainment Inc., Midway Studios Austin, Midway West and Midway Home
  Entertainment, or their successors. All rights reserved by the respective owners.
- Obtained from [ProjectDreamland/area51](https://github.com/ProjectDreamland/area51), an unofficial
  public source release that **carries no license**.
- It is included for preservation and interoperability. **No license to this code is granted or implied
  by this project**, and its copyright notices have been left in place.

## 3. Third-party code inside the original source

| Component | Location | License |
|---|---|---|
| zlib 1.2.1 (inflate), © 1995-2003 Jean-loup Gailly and Mark Adler | `Support/NetworkMgr/downloader/zlib/` | zlib license, in `zlib.h` |
| dlmalloc by Doug Lea | `xCore/x_files/Implementation/x_malloc.cpp` | Public domain, noted in the file |
| TEA cipher by Roger Needham and David Wheeler, implementation by Simon Shepherd | `xCore/x_files/Implementation/x_plus.cpp` | Public domain, noted in the file |
| `getretmips`, © 1992 X Consortium (inactive on the Vita) | `xCore/x_files/Implementation/x_debug.cpp` | MIT/X11, in the file |

The proprietary middleware and platform SDKs of the 2005 code base (among others from Sony, Microsoft,
Havok, RAD Game Tools and GameSpy) are **not** part of this repository and are not used by the port.

## 4. Libraries linked into the release

The link map of the release build lists these and no others:

| Component | License |
|---|---|
| [newlib](https://sourceware.org/newlib/) (`libc`, `libm`), VitaSDK port | BSD-style permissive licenses, see [COPYING.NEWLIB](https://sourceware.org/newlib/COPYING.NEWLIB) |
| GCC runtime (`libgcc`, `libstdc++`) | GPLv3 with the [GCC Runtime Library Exception](https://www.gnu.org/licenses/gcc-exception-3.1.html) |
| [VitaSDK](https://github.com/vitasdk/vita-headers) import stubs | MIT |

No GPL or LGPL library that would require relinking materials is linked.

## 5. Tools the player supplies

Python, FFmpeg, `libshacccg.suprx`, CapUnlocker, VitaShell and PSVshell are separate works. None of them is
distributed here.

## 6. Precompiled shaders in the release

The release download contains a shader cache (`shadercache/pack.bin`). It holds compiled GPU programs for
the shaders in `Apps/GameApp/media/` and those the port generates from them, built on the developer's
console. It contains no shader compiler and no textures, models or other game data.

## 7. Artwork and trademarks

The LiveArea images in `vita/sce_sys/` and the banner in `assets/` are custom compositions made for this
port. They include logos, characters and imagery that belong to their respective owners, and are **not**
covered by the MIT license.

*Area 51*, Midway, PlayStation, PS Vita, Xbox and all other names and logos are trademarks of their
respective owners and are used only to identify the game and the hardware.

**Rights holders:** for any concern about material in this repository, please open an issue. It will be
dealt with promptly.
