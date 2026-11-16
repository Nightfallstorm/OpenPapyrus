# Reference engine

This folder (`Source` namespace) contains the faithful re-creation of Skyrim's script engine, taken from Skyrim SE
(1.5.97). It is the baseline the improved engine in [`../engine`](../engine) is measured against.

SE (1.5.97) reversing only, at least for now.

The logic is meant to behave exactly like the vanilla game. It differs from the original binary only for readability:
clear names, structured control flow, helper functions, RAII guards in place of manual lock/flag handling, and so on.
Nothing here is an improvement over vanilla behaviour; improvements belong in `engine`.

## Goals

- Drop-in replacement of `SkyrimVM->impl` with a `Source::BSScript::Internal::VirtualMachine` instance
- The instance is a recreation of the reversed `VirtualMachine`. All logic is recreated within CLIB and/or this folder
- This covers all classes used by `VirtualMachine` (eg: `Stack`, `CodeTasklet`, etc.)
  - Apart from the exceptions below, no calls back into Skyrim.exe are made, allowing complete source code understanding
    of the engine

## What is not recreated

Exceptions to source-recreation (where we call back into Skyrim):

- Saving / loading (`SaveGame`, `LoadGame` and the related save-format handling) -- not recreated, as the amount of
  code involved is large for little benefit. These are forwarded to the original engine, which keeps vanilla save compatibility
- `MemoryManager` -- it would be possible to run the entire engine outside Skyrim's manager with our own memory
  management, but that is well outside scope

## Keeping this folder in sync with `engine`

`reference` and `engine` start from the same logic, and each fix that is not a deliberate behaviour change must be made in
**both** folders. This includes:

- Fixing a bug in the port that does not exist in Skyrim (the engine unintentionally diverging from vanilla)
- Simplifying or restructuring vanilla game logic for readability, with identical behaviour
- Corrections to reversed names, types, signatures and comments

The reverse also applies: the `engine` folder should only differ from this one for genuine improvements and tweaks
that do not exist in the vanilla game. Those are marked in `engine` with `DIVERGENCE:` comments and are **not** copied here.

This folder must never gain an improvement or a behaviour change.
