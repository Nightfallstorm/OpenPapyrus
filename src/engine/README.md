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

### Tasklet decoupling

Code: [`Tasklet/TaskletManager`](Tasklet), with the `DIVERGENCE:` sites in
[`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp).

**Vanilla:** the VM job runs `Update` as one set of jobs, then later runs every queued tasklet (one slice = up to 100 
instructions) and waits for all of them before the frame continues. Script throughput is therefore bound to the frame rate by
both the `Update` maintenance (cleanup, suspend stack popping, non-tasklet native function messages) and the later `Tasklet`
jobs.

**Engine:** `VirtualMachine::PushTask` hands the tasklet to `TaskletManager` instead of the `vmTasks` array. The manager
is a pool of worker threads that run slices as soon as they are queued, independent of frames:

- **Workers:** half the machine's hardware threads, between 1 and 6, at `THREAD_PRIORITY_LOWEST`, so other game work
  always takes precedence. The pool is created with the VM and joined when it is destroyed, before the rest of the VM's
  members.
- **Fairness:** a slice that uses its whole instruction budget re-queues itself at the back of the queue.
- **Execution barrier:** `TaskletManager::StopExecution` (usually through `TaskletExecutionGuard`) stops workers from
  picking up new tasklets and blocks until the running slices finish. Holds nest, and tasklets pushed while halted stay
  queued and run when the last hold is released. The barrier is held around:
  - `DropAllRunningData`, for the whole function. It also discards every queued tasklet (`ClearAllTasks`).
  - `SaveGame` and `LoadGame`, as a fail-safe. The VM is normally frozen at this point.
  - `ReloadType`, as a precaution.
  - `DumpRunningStacksToLog`, so the stacks are not changing while they are printed.
  
  `CleanupSave`, `CleanupObjects` and `MarkSaveInvalid` only touch temporary save data, and do not need it.
- **Freezing** is unchanged: a stack freezes itself the next time it runs, and workers keep running during a freeze, so it
  still converges.

**What does not change:** calls to functions that cannot be called from tasklets are still queued and executed by the VM's
update path, so those still follow the update cadence. `vmTasks`, `TasksToJobs` and `UpdateTasklets` are no longer fed and
are empty no-ops (the game still calls them). These are kept as-is in case tasklets enter outside out control (SKSE mod interfering, although unlikely). In those cases, the foreign tasklets will run through the vanilla path once and naturally
migrate to the engine worker path

**Limits:** vanilla runs `Update` and the tasklets in separate phases; they now overlap, as do tasklets and other game
threads. Code that relied on that separation needs its own locking, as evidenced by the execution barriers

### Dynamic array size cap

Code: `HandleARRAY_CREATE` in [`CodeTasklet.cpp`](BSScript/Internal/CodeTasklet.cpp).

**Vanilla:** the `ARRAY_CREATE` opcode (`new T[n]`) rejects any size above 128 with a script error. Arrays that come from
initialized properties or from a loaded save are not subject to this check (their size is just a `uint32_t`), so
arrays larger than 128 already exist in practice.

**Engine:** the limit is raised to 65,536 (`0x10000`) elements. The value is arbitrary and can be raised or lowered, but
it should stay modest: every element is a 16-byte `Variable`, and larger arrays take longer to create and destroy (the
creation happens while holding the VM's array lock). This only applies to a native array create like so:

(`int[] myArray = new int[X] ; X can now be up to 65,536 without rejection`)

All other places where arrays are created is unchanged. Taking advantage of this feature creates a soft-dependence on this
mod.

### Stack depth cap

Code: `AttemptFunctionCall` in [`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp).

**Vanilla:** there is no limit on how deep a stack's frames can go. Runaway recursion is bounded only by the stack page
memory budget (an allocation that is refused suspends the stack until memory is available).

**Engine:** a call made when the stack already has 2,000 frames is refused. The error "Stack overflow - returning None" is
posted, and the call returns `None` to the caller exactly like any other failed call, so the caller carries on. A runaway
recursion therefore unwinds instead of growing memory without bound. The limit is a lenient, built-in version of what the
"Recursion monitor" mod does.

The check runs for every call that goes through `AttemptFunctionCall`, whether it comes from a tasklet worker or from the
VM's update path. It does not apply to frames rebuilt from a save, which are not created through a call.


