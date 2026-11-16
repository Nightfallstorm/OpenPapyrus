# Engine

This folder (`Engine` namespace) contains the improved Papyrus engine. It started as a copy of the faithful re-creation
of Skyrim's engine in [`../reference`](../reference), and all actual improvements, fixes and tweaks to the vanilla
behavior live here.

This implementation is separate from `reference`: nothing here may call into or depend on it.

## Marking diverging changes

Every change that makes the engine behave differently from vanilla Skyrim must be marked explicitly with a comment,
using the format:

```c++
// DIVERGENCE: <What the diverging change is>
/*
 * Diverging logic
*/
```

Each divergence is also listed under *Improvements/Changes* below, and in the repo [README](../../README.md).

## Keeping this folder in sync with `reference`

Only genuine improvements, tweaks and other deliberate behavior changes that do not exist in the vanilla game belong
here as divergences. Anything else is made in **both** `engine` and `reference`. This includes:

- Fixing a bug in the port that does not exist in Skyrim (the logic unintentionally diverging from vanilla in a way that
  causes issues)
- Simplifying or restructuring vanilla game logic for readability, with identical behaviour
- Corrections to reversed names, types, signatures and comments

If a change is not marked `DIVERGENCE:`, the same change should exist in `reference`.

## Improvements/Changes

<!--TODO: Fill in as improvements are made-->
- *None yet.*
