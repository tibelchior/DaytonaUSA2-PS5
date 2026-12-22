# Licences

The port's own code (`build.sh`, `tools/`, `docker/`, `ps5/`) is released under the GNU GPL v3 (see `LICENSE`): a built title links the
GPL-3.0 PS5 platform layer. That covers only what the port's author wrote. Everything below belongs to its owners and stays under their terms.

## What this repository contains

| Path | Is | Terms |
| --- | --- | --- |
| `build.sh`, `tools/`, `docker/`, `ps5/runtime/`, `ps5/glue/`, `ps5/*.c`, `ps5/title/` | The port's own scripts and code: the relinking tools, the Windows/CRT/SDL shims, the Direct3D 11 on Vulkan layer, the PS5 glue | GPL-3.0 |
| `ps5/patches/sdl2/apply.py` | Patches applied at build time to a downloaded copy of SDL 2.28 | zlib, as SDL |
| `ps5/glue/perf_panel.h` | The performance panel (L3+R3) | MIT, see below |
| `art/` | Home-screen icon and wallpaper | See "Artwork" below |

## What is not here, and where it comes from

| Part | Project | Licence |
| --- | --- | --- |
| The game program (`daytona2.exe`) and its `ui/` folder | [wanszai/DaytonaUSA2](https://github.com/wanszai/DaytonaUSA2), PC release | No licence is published: **nothing from it is in this repository**; each player supplies their own copy |
| The game | Daytona USA 2 (1998) and Scud Race (1996), **SEGA** | SEGA's. Neither the ROMs nor anything made from them or from the exe (the relinked code, a built title) is part of this repository |
| SDL 2.28.5 | [libsdl-org/SDL](https://github.com/libsdl-org/SDL), downloaded at the checksum in `tools/pins.env` | zlib |
| The Vulkan driver | RADV from [PS5_Mesa](https://github.com/mihawk-99/PS5_Mesa), linked by [PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan) | MIT (Mesa); the stack's tools GPL-3.0 |
| The platform layer and SDK | [PS5_PayloadSDK](https://github.com/mihawk-99/PS5_PayloadSDK) | GPL-3.0 |
| The shader translator | `vkd3d-compiler` from the Fedora container image, used at build time on the exe's precompiled shaders | LGPL-2.1 |

## Artwork

`art/` shows the Daytona USA 2 title lettering, for the title's home-screen icon and wallpaper. The lettering and marks belong to SEGA and
are used only as the title's art. If a rights holder objects, they are withdrawn.

## Releases

A release is the built title, packed by `tools/package-release.sh`, with none of the game's files: no ROM set, no `ui/` folder, no
`daytona2.exe`. Its `eboot.bin` does hold the program of the PC release, relinked for the PS5, and its shaders translated. That program
has no published licence: if its author objects, the release is withdrawn. The licence texts of what is linked in are in `licenses/`.

## Performance panel (outrun2-decomp)

The performance panel (L3+R3), in `ps5/glue/perf_panel.h`, takes its look and its 10-second history from the performance overlay of
[r4dius/outrun2-decomp](https://github.com/r4dius/outrun2-decomp) (commit 260995b) by r4dius and contributors. Its README releases it under
the MIT License and asks that reuse keeps a reference to the project and its contributors. The `LICENSE` file that README mentions was not
in the repository at that commit, so the standard MIT text follows.

Copyright (c) r4dius and contributors (outrun2-decomp)

> Permission is hereby granted, free of charge, to any person obtaining a copy of this
> software and associated documentation files (the "Software"), to deal in the Software
> without restriction, including without limitation the rights to use, copy, modify,
> merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
> permit persons to whom the Software is furnished to do so, subject to the following
> conditions:
>
> The above copyright notice and this permission notice shall be included in all copies
> or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
> INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
> PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
> HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
> CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE
> OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
