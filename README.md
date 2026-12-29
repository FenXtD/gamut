# Gamut Engine

<p align="center">
  <a href="https://github.com/FenXtD/gamut">
    <picture>
      <source media="(prefers-color-scheme: dark)" srcset="assets/brand/gamut-logo-dark.svg">
      <img src="assets/brand/gamut-logo-light.svg" width="400" alt="Gamut Engine logo">
    </picture>
  </a>
</p>

## 2D and 3D cross-platform game engine

**Gamut is a feature-packed, cross-platform game engine to create 2D and 3D games from one
unified editor, Gamut Studio.** It comes with the tools a game needs out of the box, so you can
focus on making the game instead of reinventing the wheel. Games export to the major desktop
platforms (Linux, macOS, Windows) and to the Web.

Start with ready-made Behaviours and build a whole level without writing code. When you want
more, move up to visual scripts, then Luau, then C++. All of them run in the same project, so
growing never means starting over.

## Free, open source and independent

Gamut is completely free and open source under the permissive [Apache License 2.0](LICENSE).
No strings attached, no royalties, nothing. Your games are yours, down to the last line of engine
code. The third-party libraries and assets Gamut uses, with their copyright holders and licence
texts, are listed in [`COPYRIGHT.txt`](COPYRIGHT.txt).

Gamut was started by [Fahim](https://github.com/FenXtD) in November 2026 with one goal: a single
engine where a first-timer and a graphics programmer can open the same project and both get
something done. It is young and pre-release, and [Known limitations](docs/KNOWN_LIMITATIONS.md)
says honestly, subsystem by subsystem, what is solid and what is not.

[![Screenshot of Gamut Studio playing the Monument demo: a steel sculpture of the Gamut mark stands on a stone plinth at the end of a jetty, over a still lake with rocks and a hazy afternoon sky, with the Hierarchy, Assets and Inspector panels around the viewport](docs/images/showcase.jpg)](https://github.com/FenXtD/gamut-demo-projects/tree/main/monument)

## Getting the engine

### Binary downloads

Pre-release builds of Studio, the player and the command-line tools for Linux x86_64, macOS arm64
and Windows x86_64, plus the Web player, are on the [releases page](https://github.com/FenXtD/gamut/releases).
Check them against `SHA256SUMS.txt`. They are unsigned, so SmartScreen and Gatekeeper warn on
first launch.

### Compiling from source

```bash
git clone https://github.com/FenXtD/gamut.git && cd gamut
cmake --preset release && cmake --build --preset release
```

Then make a project and open it:

```bash
B=build/release/bin
$B/gamut new MyGame --template 3d   # `gamut templates` lists the others
$B/gamut run MyGame                 # play it in a window
$B/gamut_editor MyGame              # open it in Gamut Studio
$B/gamut export MyGame --out dist   # a player build for this platform
```

CMake fetches every dependency from pinned, hash-verified archives. See
[Getting started](docs/GETTING_STARTED.md) and [Building](docs/BUILDING.md) for the toolchain on
each platform, faster presets and single-module builds.

## Community and contributing

Gamut is built in the open. Questions, bug reports and ideas are welcome in
[Issues](https://github.com/FenXtD/gamut/issues) and
[Discussions](https://github.com/FenXtD/gamut/discussions).

To get started contributing to the project, see the [contributing guide](CONTRIBUTING.md).
This document also includes guidelines for reporting bugs. Security problems go to the [security policy](.github/SECURITY.md)
instead of a public issue, and everyone taking part follows the [code of conduct](.github/CODE_OF_CONDUCT.md).
The people behind Gamut are listed in [AUTHORS.md](AUTHORS.md).

## Documentation and demos

The documentation lives in [`docs/`](docs/README.md): start with
[Getting started](docs/GETTING_STARTED.md), follow [the journey](docs/journey/README.md) from a
first level to a shipped game, and keep the [User guide](docs/USER_GUIDE.md) and the
[script reference](docs/SCRIPT_REFERENCE.md) at hand. The script reference is also available from
inside Gamut Studio.

Playable demos live in their own repository, [gamut-demo-projects](https://github.com/FenXtD/gamut-demo-projects). The
[Monument](https://github.com/FenXtD/gamut-demo-projects/tree/main/monument) is the scene pictured above
([in-game frame](docs/images/monument.jpg)); the [Foundry](https://github.com/FenXtD/gamut-demo-projects/tree/main/showcase) shows a
character walking through a lit hangar. Release packages include the demo games in `samples/`.
`gamut new --template` creates a project from any of the built-in templates (`gamut templates`
lists them).
