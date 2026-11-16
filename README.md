# PapyrusNative

A re-creation of Skyrim's Papyrus script engine (`BSScript`), with new improvements and tweaks on top.

The engine is reverse engineered from Skyrim SE 1.5.97 and rebuilt as readable C++, so the original behavior can be
understood, verified and then improved. The long-term direction is a complete Papyrus engine, reimagined as JIT compiled.

## Layout

The source is split into two parallel implementations of the same engine:

| Folder                           | Namespace | Purpose                                                                   |
|----------------------------------|-----------|---------------------------------------------------------------------------|
| [`src/reference`](src/reference) | `Source`  | The faithful re-creation of Skyrim's engine. Behaves like the vanilla game |
| [`src/engine`](src/engine)       | `Engine`  | The improved engine. All real improvements and tweaks live here           |

The two implementations are fully independent: `engine` does not call into `reference`.

See each folder's README for the rules on how the two are kept in sync.

The [`src/hook`](src/hook) folder contains the hooks that install the engine into Skyrim.

## Changes from the vanilla engine

Everything below is a deliberate difference between `engine` and Skyrim's own behavior.

<!--TODO: Fill in as improvements are made. Each entry should match a `DIVERGENCE:` comment in `src/engine`-->
- *None documented yet.*
