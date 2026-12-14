# MCLA PC

A native Windows and D3D12 project that rebuilds *Midnight Club: Los Angeles* (Xbox 360) from a
static recompilation of the retail executable, so guest PowerPC never runs in an interpreter or JIT.
The host supplies the Xbox 360 kernel, XAM, audio, input, the RPF3 filesystem and the GPU command
path. No retail content is bundled, so supply your own legally dumped game files.

![Title screen, Hollywood Freeway](screenshots/01_title_hollywood.png)
![Night city driving](screenshots/05_driving.png)

**Status.** The port reaches the title screen, menus, cutscenes and freeway driving with real assets, while
rendering work is ongoing. Defaults, open issues and dated evidence live in
[docs/STATUS_CURRENT.md](docs/STATUS_CURRENT.md), with switches in [docs/SWITCHES.md](docs/SWITCHES.md).

## Requirements

Windows 10 or 11, x64, with a DirectX 12 capable GPU. Install Visual Studio 2022 Build Tools with
MSVC `14.44.35207` and Windows SDK `10.0.26100.0` at their default paths, LLVM at
`C:/Program Files/LLVM` for `clang-cl`, `lld` and `llvm-rc`, plus CMake 3.25 or newer, Ninja and
Python 3.14. Run the batch scripts from `cmd.exe`.

Gitignored content is required at configure time, including `.research/XenosRecomp` and
`.research/XenonRecomp` with their `thirdparty` trees, the UnleashedRecomp Xenon headers and the SDL3
3.2.6 binaries at `third_party/SDL3/lib` (`SDL3.lib`, `SDL3.dll`), since only headers are committed.
The `generated/ppc_xenon/ppc_recomp.0.cpp` through `ppc_recomp.175.cpp` units come from XenonRecomp
and your own `default.xex` via `config/mcla_xenonrecomp.toml`. CMake fails unless all 176 units exist,
and the directory is never hand-edited.

Game data goes in `game_data/` as `default.xex` plus `xarchive_cache.rpf` with matching audio and
music content, found beside `mcla.exe` or in the working directory. A development build needs
`dxcompiler.dll` and `dxil.dll` beside `mcla.exe` or `MCLA_DXC_DIR`, else only cached draws render.

**Clean checkout caveat.** A fresh clone does not configure. It has no `.research` trees, no SDL3
binaries and no `generated/ppc_xenon` units, while a working tree already contains all three.

## Build

```bat
build_on_e.bat
```

The script configures CMake and Ninja for `clang-cl` and builds `build\mcla.exe`. The historical name
does not tie it to a drive letter, and `build_on_e.bat build` skips configure for an incremental
build. `configure.bat` configures only and `ninja_build.bat` runs a verbose rebuild.

## Run

```bat
run_mcla.bat
```

It starts one foreground instance, refuses a second, writes `cache/mcla.toml` defaults and keeps a
log pair in `build\w<timestamp>.log` for every run. `run_mcla.bat --help` lists the options, and the
soak tools give bounded runs.

```bat
python tools\soak_run.py --tag test --secs 20 --scale 1
python tools\soak_census.py build\w<timestamp>.log build\baseline.log
```

## Launcher

Launcher development lives in
[3bdull4h2008/mcla-launcher](https://github.com/3bdull4h2008/mcla-launcher), outside this tree. It
writes `cache/mcla.toml` and starts `build/mcla.exe` without modifying the executable.

## Legal

No game assets, executables or ripped content are included. Supply your own copy of the game, as
*Midnight Club* and related names belong to their respective owners. This is an unofficial fan
recompilation with no affiliation or endorsement, and the project icon is original. Host code is MIT
licensed under `LICENSE.txt` for this repository's code only, not the game or retail data.

## Credits

* XenonRecomp for the PowerPC to C++ recompiler.
* Xenia and LARecomp for public reference on Xbox 360 behaviour and guest research facts.
* Vendored libraries credited in `third_party/` and `CMakeLists.txt`.
