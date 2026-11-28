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
    see. Saves are unchanged: parked stacks are moved back to the vanilla queues before `SaveGame`. See the
    [engine README](src/engine/README.md#event-based-stack-suspension).
- **No array registry.** Vanilla keeps every array in a locked list that `Update` polls every frame to find dead ones. The
    engine does not register arrays, so they die with their last reference. The list the original save and load code reads
    is rebuilt for `SaveGame` and dropped afterwards. See the [engine README](src/engine/README.md#array-registry).
- **Update window.** In vanilla, a script that calls a native which cannot run on a tasklet worker (most gameplay natives, such
    as `Game.GetPlayer` or `ObjectReference.GetItemCount`) is parked and gets one such call per `Update`, about one per frame.
    The engine lets workers hand those calls to the update thread while `Update` runs: the update thread opens a window at
    the start of `Update` and serves the handed-over calls at the end of it, for the rest of the update budget. Hundreds of
    calls per frame are served instead of one per script. Latent natives are not handed over and keep the one-per-frame path.
    See the [engine README](src/engine/README.md#update-window).
