# Daytona USA 2 for PS5 (PPSA99811)

A static relink of the closed PC build (`daytona2.exe`, release 0.0.18 of [wanszai/DaytonaUSA2](https://github.com/wanszai/DaytonaUSA2))
for the PS5: the exe's x86-64 code runs natively; every Windows/CRT/SDL import is a shim (`ps5/runtime`), and its Direct3D 11 renderer runs
on the console's GPU through a Direct3D 11-on-Vulkan layer. Plays on the console.

**No game code or data is in this repository.**

## Playing a release

1. Unzip the release and copy `PPSA99811` to `/data/homebrew/PPSA99811` on the console.
2. Put your own game files into its `pc/` folder: the `ui` folder from
   [DaytonaUSA2-0.0.18-PC.zip](https://github.com/wanszai/DaytonaUSA2/releases/tag/0.0.18) and the arcade ROM sets.
   `PUT_THE_GAME_FILES_HERE.txt` there lists them.

## Building

Needs Docker, and `unzip` and `rsync` on the host. Put these in `rom/` (or point `ROM_DIR` at them):

| file | what it is | needed |
| --- | --- | --- |
| `DaytonaUSA2-0.0.18-PC.zip` | the PC release, [download](https://github.com/wanszai/DaytonaUSA2/releases/tag/0.0.18) | yes |
| `dayto2pe.zip` | the arcade set of Daytona USA 2 Power Edition | yes |
| `daytona2.zip` | the arcade set of Daytona USA 2 | optional: an extra track |
| `scud.zip` | Scud Race, MAME parent set (`epr-19688.17` to `epr-19691.20`; the `scudau` chips are refused) | optional: an extra track |

    ./build.sh all     # then copy dist/PPSA99811 to /data/homebrew/PPSA99811 on the console

The first build compiles the PS5 toolchain (1 to 2 hours). See the top of `build.sh` for the single steps and settings.

## Picture and controls

- 4K (3840x2160) by default; `data/output` in the title folder holding `1440`, `1080` or `720` picks a smaller picture.
- The left stick steers on a curve; `data/steering` holds 0 (straight) to 100 (cubic), 70 by default.
- L3+R3 shows the performance panel: frame rate, CPU time of the drawing thread and GPU time.

## When something goes wrong

The log is `data/daytona2.log` (the run before: `daytona2.prev.log`). Empty files in `data/` switch these on:

- `status`: once a second, the frames presented and where each of the game's threads is (for freezes);
- `sr_profile`: the CPU sampling profiler;
- `nogpu`: the exe's own CPU renderer instead of the GPU (slow).

`SYSTEM_XO_VIOLATION` on the error screen means something read the PS5's execute-only code memory; the console then logs nothing.

## A new release of the PC version

`tools/mkimage.py` finds what it replaces by symbol name. One thing it cannot find by itself is `BIASED`: loops whose table address the
compiler offset (`lea TABLE-START`), which must be re-checked for each release, or the title dies with `SYSTEM_XO_VIOLATION`.

## Host test

`tools/host/build-host.sh` (after one `./build.sh runtime`; uses the Python module `capstone` if it is installed), then put the ROM sets and
the release's `ui/` folder in `build/run` and run `SR_DUMP=60 tools/host/run-host.sh 45`. It draws with a software Vulkan driver.

Licences and credits: `LICENSING.md`. The upstream exe has no licence: see "Releases" there.
