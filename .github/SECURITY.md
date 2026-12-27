# Security policy

Gamut loads files from strangers (models, scenes, saves, packs) and talks to the network, so it is a
real attack surface even before 1.0. If you find a way to make it do something it shouldn't, thank
you, and please tell me quietly first.

Gamut is early-stage software. Don't assume production security guarantees yet.

## Reporting a vulnerability

Use GitHub's [private vulnerability reporting](https://github.com/FenXtD/gamut/security/advisories/new).
Please don't open a public issue or publish exploit details for something that isn't fixed yet.

A useful report includes:

- the affected commit and platform
- safe steps to reproduce it
- what you expected and what happened
- the impact, and whether project files or user data can be affected

## What counts as sensitive

Asset import and archive extraction; project, scene and save deserialisation; scripts and plugins;
anything that touches the network; paths and the filesystem; the build and cook pipelines and
downloaded dependencies. Treat all external input as untrusted. Sizes, paths, versions, references
and decompression limits get validated, and imported content is never executed during inspection.

## Trust model

Opening a project means trusting it, like running a program its author sent you.

- **Native plugins** under `plugins/` are native code with the same access as Gamut itself. Studio loads a project's editor plugins when the project opens, unless it is in safe mode. Play, `gamut run` and exported games load its player plugins. There is no sandbox (docs/PLUGINS.md).
- **Bridges** are helper programs a project declares under `"bridges"` in `gamut.project`. A script's `bridge.open(name)` starts one with the project's command line while the game plays in Studio, `gamut run` or an export. A script can start only bridges the project declares, but the project can declare any command.
- **Luau scripts** run in a sandbox (`luaL_sandbox`) with per-call time and memory limits and no general file or process access: saves and screenshots go to their own folders under checked names. That protects against a buggy script, not against a hostile project, because the project's plugins and bridges are outside the sandbox.
- **Content without code** (models, textures, audio, scenes and saves from elsewhere) is untrusted input and validated before use, as described above.

A way to run code from a project that has neither plugins nor bridges is a vulnerability; please report it.

## Supported versions and response times

Before 1.0.0, only the latest release (and `main`) gets security fixes. Private reports are
acknowledged within 3 working days, and fixes ship as patch releases with a published advisory. The
full procedure, including how dependency advisories are handled, is in
docs/RELEASE_PROCESS.md.

Crash reports and diagnostics bundles never leave your machine unless you send them. See
docs/DIAGNOSTICS.md for what they contain.
