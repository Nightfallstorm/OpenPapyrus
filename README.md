# OpenPapyrus

> **If you are a papyrus scripter who wishes to contribute, help is wanted for unit tests! See [`unit-test`](unit-test/README.md)**.

A re-creation of Skyrim's Papyrus script engine (`VirtualMachine`), with new improvements and tweaks on top.

The engine is reverse engineered from Skyrim SE 1.5.97 and rebuilt as readable C++, so the original behavior can be
understood, verified and then improved. The long-term direction is a complete Papyrus engine with significant improvements
to script processing, bug fixes, and papyrus native APIs for great parallelization and functionality to improve the capabilities
of papyrus scripts to do work efficiently.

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

- **Tasklet decoupling.** Script execution no longer runs inside the per-frame VM job. In vanilla, every queued tasklet
  (a slice of up to 100 Papyrus instructions) is run and waited for as part of the frame, so how fast scripts run is tied
  to the frame rate. The engine hands tasklets to a small pool of low-priority worker threads
  ([`TaskletManager`](src/engine/Tasklet)) that run them as soon as they are queued, independent of frames. The workers
  never take precedence over other game work, and execution is halted around the operations that need a quiet VM
  (`DropAllRunningData`, `SaveGame`, `LoadGame`, `ReloadType`, `DumpRunningStacksToLog`). See the
  [engine README](src/engine/README.md#tasklet-decoupling) for how it works and its limits.
- **Larger dynamic arrays.** The size limit for arrays created in scripts (`new T[n]`, the `ARRAY_CREATE` opcode) is raised
  from 128 to 65,536 elements. Vanilla already allows larger arrays from initialized properties and saves; only the
  runtime check on the opcode was this small. See the [engine README](src/engine/README.md#dynamic-array-size-cap).
- **Integer division by -1 does not crash.** In vanilla, `-2147483648 / -1` and `-2147483648 % -1` crash the game. The engine returns
    `-2147483648` and 0. See the [engine README](src/engine/README.md#integer-division-by--1).
- **Stack depth cap.** A call made when a stack already has 2,000 frames is refused with a "Stack overflow" error and
    returns `None` to the caller. Vanilla has no depth limit; runaway recursion is bounded only by the stack memory
    budget. See the [engine README](src/engine/README.md#stack-depth-cap).
- **Slab stack memory.** Stack frames no longer each get their own heap page behind a global lock. The VM's page policy is
    replaced by one that gives every stack a single 2 KB slab (frames are packed into it), recycles freed slabs and caps total
    stack memory at 200 MB. Calls and returns stop allocating, and variable access searches one page instead of several.
    See the [engine README](src/engine/README.md#stack-memory-policy).
- **Event-based stack suspension.** Vanilla parks every stack that cannot continue (object not initialized, object locked by
    another stack, out of memory) in one queue and retries all of them once per frame, and nearly every retry fails. The
    engine parks stacks per object ([`SuspendedStackManager`](src/engine/Stack/Suspension)) and wakes the next waiter as
    soon as a function call or return frees the object's lock, with a per-frame sweep as the fallback for releases it cannot
    see. A stack waiting for initialization releases the caller so the initializer can return to it.
    Saves are unchanged: parked stacks are moved back to the vanilla queues before `SaveGame`. See the
    [engine README](src/engine/README.md#event-based-stack-suspension).
- **Aborted calls no longer end the caller.** In vanilla, when a script's call fails (a missing function, for example) while another
    stack holds the lock of the script's object, the queued return can pop the caller's frame instead, and the rest of the calling
    function silently never runs. The engine keeps the two cases apart and the caller continues. See the
    [engine README](src/engine/README.md#aborted-calls-on-a-worker).
- **Update window.** In vanilla, a script that calls a native which cannot run on a tasklet worker (most gameplay natives, such
    as `Game.GetPlayer` or `ObjectReference.GetItemCount`) is parked and gets one such call per `Update`, about one per frame.
    The engine lets workers hand those calls to the update thread while `Update` runs: the update thread opens a window at
    the start of `Update` and serves the handed-over calls at the end of it, for the rest of the update budget. Hundreds of
    calls per frame are served instead of one per script. Latent natives are handed over too. Natives that scripts poll right
    after starting something (`UI.IsMenuOpen`, `Utility.IsInMenuMode`, `Scene.IsPlaying`, ...) are kept a frame apart, see
    [compatibility helper](src/engine/README.md#compatibility-helper).
    See the [engine README](src/engine/README.md#update-window).
- **Compatibility helper.** Running many natives per frame breaks scripts that depended on vanilla's one native per frame. The
    engine keeps a frame apart only the natives that were found to break: readers that scripts poll after starting something
    (`UI.IsMenuOpen`, `GetAnimationVariableBool`, `Is3DLoaded` after `PlaceAtMe`, ...), `Debug.SendAnimationEvent` (an attack sent from an `OnAnimationEvent`
    handler in the same frame the event arrives is dropped by the game), and spell, perk and equip natives acting on the same
    actor (`RemoveSpell` only queues the removal while `AddSpell` applies at once, so remove then add in one frame leaves the
    ability removed), and effects that are started and stopped right away (`EffectShader.Play` only queues the effect, so a `Stop` in the
    same frame misses it and the effect stays on), and calls whose result is read or replaced right away (`Actor.Kill` then `IsDead`, `Actor.StopCombat` then
    `StartCombat`, `Game.FastTravel` then the player's location). Calls from a stack that was woken on the update thread are kept apart the same way. Everything else keeps the speedup. See the [engine README](src/engine/README.md#compatibility-helper) and
    the [Compatibility README](src/engine/Compatibility/README.md).
- **Missing type references.** In vanilla, a script that uses a type from a mod that is not installed (an optional framework,
    for example) survives or dies depending on load order: a script linked before the missing type is processed keeps working
    and simply holds `None`, but a script linked after it is marked invalid completely, losing all its functions, variables and
    properties. The engine lets the later script link too, with the same invalid type the earlier one holds, so both behave the
    same and only the logic that touches the missing type errors. See the
    [engine README](src/engine/README.md#missing-type-references).
- **Argument validation message.** In vanilla, a call whose arguments do not match the function's signature logs a bare
    "Incorrect number of arguments passed. Expected N, got M." or one "Type mismatch for argument N." line with nothing 
    saying which function was called or what was passed. The engine logs one error per failed call that names the
    function with its full signature and lists the argument types it received. See the
    [engine README](src/engine/README.md#argument-validation-message).
- **Missing functions and parents do not crash.** In vanilla, calling a global function that does not exist through
    `DispatchStaticCall` (used by the game and plugins), or a parent call from a script that no longer has a parent, crashes the
    game. The engine logs an error instead. See the [engine README](src/engine/README.md#missing-functions-and-parents).
- **No objects of scripts that failed to link.** In vanilla, a script that fails to link gets objects with no room for variables
    on every lookup after the one that linked it (a quest script bound again when a save is loaded, for example), and functions it inherits from a
    valid parent still run on them and write past the end of the object, corrupting the memory next to it. The engine refuses
    to create objects of such a script. See the [engine README](src/engine/README.md#objects-of-invalid-types).
- **Stack ID 0 is never used.** In vanilla, the first stack created after a VM reset or new game gets ID 0. The engine
    skips that ID so that `PapyrusVM.ShallowClone`, which returns 0 to the clone and the clone's stack ID to the original
    stack, can always tell the two apart. See the [engine README](src/engine/README.md#stack-id-0-reserved).
- **Frozen stacks are not lost.** In vanilla, a script that was frozen for a save or load is dropped for good when its object is
    locked by another stack at the moment it should resume. The engine keeps it and retries on the next `Update`. See the
    [engine README](src/engine/README.md#thawing-after-a-save-or-load).
- **Larger delayed-call pools.** In vanilla, `SkyrimVM` queues delayed native calls (`RemoveItem`, `MoveTo`, `SetPosition`,
    `DropObject`, and others that must run at a render-safe point) in four queues that each take their nodes from a pool of
    only 512 entries, with no overflow. When more than 512 are pending in a frame, the push fails, so a latent call such as
    `RemoveItem` logs "did not successfully start" and aborts. The hook gives each of the four queues its own pool of 16,384
    entries (256 KiB each, 1 MiB in total). See the [hook README](src/hook/README.md#delayed-call-pools).
- **VR Playroom parking (VR only).** In vanilla VR, with `bLoadVRPlayroom` enabled, the player starts in the VR Playroom, a real
    session that can be navigated before the real game loads, and mod scripts treat it as the real game, which subtly breaks
    them. The engine parks every script that is not part of the playroom for as long as the playroom is active, and resumes them
    when it is not. See the [engine README](src/engine/README.md#vr-playroom-parking).
- **Natives never run on tasklet workers.** In vanilla, a native registered as callable from tasklets runs on a job thread during the
    frame's job phase, alongside the other jobs of that phase; the main thread joins them all before the frame moves on, so it
    never overlaps with the rest of the frame's work. With tasklet decoupling, workers run continuously, including while the
    main thread is busy with the rest of the frame, so a plugin native that is only safe in the vanilla arrangement can break.
    NiOverride (RaceMenu/skee) was the canary: it registers its natives as tasklet-safe, and `NiOverride.UpdateNodeTransform`
    crashed in game code (a null skeleton node) in a Skyrim VR run. Rather than keep a list of such plugins, the engine treats
    every native as not callable from tasklets, so each one runs on the update thread (handed over through the update window), the
    context vanilla already used for non-tasklet natives. The exceptions are SKSE's `ModEvent`, `UICallback` and `SpawnerTask` (except `Run`),
    whose natives stay on the worker so a save cannot catch a script between creating an object and sending it. Script functions are unaffected. The cost is throughput for
    natives that vanilla ran on tasklets (`Math.*`, `Game.GetForm`): about 400-800 calls per frame in a benchmark, instead of the tens of
    thousands of calls per second they ran at before, but still 13-25x the vanilla rate (about 30 per frame). Natives that were
    already non-tasklet in vanilla, which is most of what real scripts call, run 70-700x faster than vanilla (about 1 per frame).
    See the [engine README](src/engine/README.md#natives-never-run-on-tasklet-workers).
- **Array element stores are locked.** In vanilla, `ARRAY_SETELEMENT` (`arr[i] = x`) writes the element without taking the array's
    lock, because the code meant to hold the array locks the element instead, and elements are never arrays. Reads
    (`ARRAY_GETELEMENT`, `ARRAY_FINDELEMENT`) do take the lock, so a store on one thread could be read half-written on another.
    The engine locks the array that contains the element, so stores and reads use the same lock. See the
    [engine README](src/engine/README.md#array-element-stores).
\n
- **Array comparisons cannot deadlock.** In vanilla, two scripts comparing the same two arrays in opposite order can each hold one
    array's lock and wait for the other forever. The engine always locks them in the same order. See the
    [engine README](src/engine/README.md#array-comparison-lock-order).
- **Round-robin cleanup keeps going after an erase.** In vanilla, the per-frame sweeps that release detached objects and unreferenced
    arrays stop after a single erase when it happens at the starting position, so a backlog drains at about one entry per frame and the
    rest of the cleanup budget goes unused (the bug the GC Bug Fix mod patches). The engine takes as many steps as there were
    entries at the start of the sweep, within the same time budget. See the [engine README](src/engine/README.md#round-robin-cleanup).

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

See [CONTRIBUTING.md](CONTRIBUTING.md) for the commit format, the rules for keeping `engine` and `reference` in sync, and how to document a change.
