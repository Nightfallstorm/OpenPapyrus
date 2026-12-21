# OpenPapyrus

> **If you are a papyrus scripter who wishes to contribute, help is wanted for unit tests! See [`unit-test`](unit-test/README.md)**.

A re-creation of Skyrim's Papyrus script engine (`VirtualMachine`), with new improvements and tweaks on top.

The engine is reverse engineered from Skyrim SE 1.5.97 and rebuilt as readable C++, so the original behavior can be
understood, verified and then improved. The long-term direction is a complete Papyrus engine with significant improvements
to script processing, bug fixes, and papyrus native APIs for great parallelization and functionality to improve the capabilities
of papyrus scripts to do work efficiently.

## Layout

The source holds two implementations of the engine:

| Folder                           | Namespace | Purpose                                                                                       |
|----------------------------------|-----------|-----------------------------------------------------------------------------------------------|
| [`src/engine`](src/engine)       | `Engine`  | The engine that is installed and developed. It started as a copy of `reference` and is free to diverge |
| [`src/reference`](src/reference) | `Source`  | A historical re-creation of how Skyrim's engine works in vanilla. Frozen, not kept in sync with `engine` |

The two implementations are fully independent: `engine` does not call into `reference`, and changes to `engine` are not
copied to `reference`.

The [`src/hook`](src/hook) folder contains the hooks that install the engine into Skyrim.

## Changes from the vanilla engine

The engine deliberately differs from Skyrim's own behavior in many places. How each change works, what vanilla does
instead, and its limits are documented in the [engine README](src/engine/README.md#improvementschanges)

## Building

OpenPapyrus needs the [`virtualmachine-re`](https://github.com/Nightfallstorm/CommonLibSSE/tree/virtualmachine-re) branch of
CommonLibSSE-NG, with its submodules, and [vcpkg](https://github.com/microsoft/vcpkg). Copy `local-env-TEMPLATE.cmake` to
`local-env.cmake` and fill in both paths.

The branch is temporary, its changes are planned to go upstream
([#2](https://github.com/Nightfallstorm/OpenPapyrus/issues/2)).

**Windows:** install Visual Studio with the "Desktop development with C++" workload (and "C++ Clang tools" for the `clangcl`
presets), then run from an *x64 Native Tools Command Prompt*:

```
cmake --preset build-relwithdebinfo-windows-msvc-flatrim
cmake --build --preset relwithdebinfo-windows-msvc-flatrim
```

`cmake --list-presets` shows the others (VR, debug, clang-cl).

**Bundle:** every build creates a zip file for Nexus or mod organizers for easy install:

```
build/<preset>/bundle/Open Papyrus X.Y.Z/
├── SKSE/Plugins/OpenPapyrus.dll
├── SKSE/Plugins/OpenPapyrus.pdb
├── Scripts/PapyrusVM.pex
└── Scripts/Source/PapyrusVM.psc
build/Open Papyrus X.Y.Z.zip
```

The VR build creates `Open Papyrus VR X.Y.Z` instead. The bundle and the zip are rebuilt from scratch every time

The build also zips the [`unit-test`](unit-test) folder as it is, to `build/Open Papyrus Unit Test X.Y.Z.zip`. Whatever is in
the folder goes in, so files can be added or removed without touching the build

**Linux:** see [linux-cross-compile](linux-cross-compile/README.md).

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) for the commit format and how to document a change.
