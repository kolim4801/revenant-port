# revenantport v1.0.1 (Stable)

revenantport is a clean-room native 64-bit reimplementation of **Revenant**
(1999) for Linux x86_64 and ARM64, written in pure C11 with SDL2. It bundles
**revenant-editor**, a map editor for modders.

## Highlights

- Quaternion SLERP leg and character animations, per-pixel world lightmaps,
  and full spell and VFX parity.
- 1:1 1999 retail VFX, including the Keep Summoning `gvortex`, 32+ retail
  spells and 12 talisman combos decoded from CGSR `.i2d` and `.i3d` effects,
  directional combat impacts, and flickering torches.
- Full story and quest scripting parity across the Keep, Ogrok Arena, Spider
  Island, and Final Sanctuary.
- 3D Z-buffer occlusion, area-accurate 1999 lighting, and smooth 360° steering.
- Four-hero local co-op and local shared-screen versus mode (`--versus` /
  `--mp-module`). Opt-in Endless Mode uses
  `--endless` and supports difficulty scaling through `--players 8`.
- Reported stable release validation passed 52/52 CTest cases with synthetic
  and retail data.

## Game data

Use your own GOG 1.22L copy of Revenant. The project includes zero
copyrighted game assets. This is an independent, unaffiliated community project.
[Project page](https://goodoldgames.dev/en/page/revenant) · [Legal](LEGAL.md)

## Install

From the extracted Linux binary release, use your unpacked GOG installer tree
or offline installer EXE. The EXE requires `innoextract`.

```sh
./install.sh --source "<dir-or-exe>" --prebuilt
```

By default, the installer writes data and `revenant.ini` under
`${XDG_DATA_HOME:-$HOME/.local/share}/revenantport` and installs the binaries
in `$HOME/.local/bin`. Pass the installed paths via `--data` and `--settings`
when launching `revenantport`. In a source checkout, use `./tools/install.sh`
to install data.

## Build

Install a C11 compiler, CMake, pkg-config, and the SDL2 development package.

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j && ctest --test-dir build --output-on-failure
```

For ARM64 cross-builds, set `RVN_VIM1S_CROSS_ROOT` to the directory containing
the aarch64 musl toolchain and static SDL2. It defaults to `/opt/vim1s-cross`.
The toolchain file also accepts a CMake override via `-DRVN_VIM1S_CROSS_ROOT=...`.
See the [VIM1S cross-build runbook](docs/VIM1S.md).

## Quickstart

Run these commands from the binary release directory or your local `build/`.

```sh
./revenantport --data "/path/to/Revenant" --menu
./revenantport --data "/path/to/Revenant" --spawn Town --coop 4
./revenantport --data "/path/to/Revenant" --endless --players 8
./revenant-editor --help
```

[Changelog](CHANGELOG.md) · [Credits](CREDITS.md) · [Third-party notices](THIRD_PARTY.md) · [Clean-room methodology](CLEAN_ROOM.md)

[Source code license (GPL-3.0-or-later)](LICENSE) · [Documentation license (CC BY 4.0)](LICENSE-docs)
