# Engine

This folder (`Engine` namespace) contains the Papyrus engine that OpenPapyrus installs into the game. It started as a copy
of the re-creation of Skyrim's engine in [`../reference`](../reference), and has since been free to diverge from vanilla:
improvements, fixes, tweaks and restructuring all happen here.

This implementation is separate from `reference`: nothing here may call into or depend on it. `reference` is kept as a
historical record of how the vanilla engine works and is **not** kept in sync. A change here is not copied there, and
there is no requirement to mark or track differences between the two.

## Unified build (SE, AE and VR)

One DLL serves Skyrim SE, AE and VR. CommonLibSSE-NG is built with all three runtimes enabled (`ENABLE_SKYRIM_SE`,
`ENABLE_SKYRIM_AE`, `ENABLE_SKYRIM_VR`, all on), and nothing in `engine` or `hook` is compiled out for a runtime. Anything that
depends on the runtime is decided when the game loads, through `REL::Module::IsVR()` and the `REL` relocation helpers..

**The one layout difference: `IVirtualMachine`.** The VR `IVirtualMachine` vtable has two virtuals that SE/AE do not
(`ForEachBoundObjectVR` at 0x1B and `ObjectHasMemberMethod` at 0x1D), so every slot after 0x1A is shifted by two. The other
interfaces (`IVMObjectBindInterface`, `IVMSaveLoadInterface`) and `sizeof(VirtualMachine)` (0x9518) are the same on all runtimes.
- [`IVirtualMachine.h`](BSScript/IVirtualMachine.h) always declares the full VR layout (56 slots, 0x00 to 0x37), and
  `VMInterface` is built from it.
- On SE/AE, the `VMInterface` constructor calls `patchIVirtualMachineVTable` ([`VMInterface.cpp`](BSScript/Internal/VMInterface.cpp)),
  which rewrites the vtable in place so the game finds every function in its own slot: `ForEachBoundObject` is copied from 0x1C
  to 0x1B, and slots 0x1E to 0x37 move down to 0x1C to 0x35. The vtable lives in `.rdata`, so the patch makes it writable
  with `VirtualProtect` first, then restores the protection. A failure there stops the game with an error message, because a
  half-aligned VM table would corrupt calls. It runs once, and not at all on VR.
- **Never call a `VMInterface` virtual through the compiled `IVirtualMachine` slot index.** The compiled indices are the VR
  ones, so on SE/AE they are wrong after 0x1A. Only the game calls the table. Open Papyrus reaches the VM through
  CommonLibSSE-NG's `RE::BSScript::Internal::VirtualMachine` wrappers, which pick the slot with `REL::RelocateVirtual` at runtime
  (for example `ForEachBoundObject` is 0x1B on SE/AE and 0x1C on VR).
- `ObjectHasMemberMethod` and `ForEachBoundObjectVR` are always compiled. The game calls them only on VR.

**Runtime checks:** VR-only behavior is gated with `REL::Module::IsVR()`, because the code is always compiled.
- [VR playroom parking](#vr-playroom-parking): `VR::IsPlayroomActive()` reads VR-only offsets and must **only** be called after
  an `IsVR()` check. Its callers (`OpenVM.cpp`, `SuspendedStackManager.cpp`) already do that.
- `ReturnToMainMenuHook::Install()` returns unless the game is VR.
- Hook relocation IDs are runtime-aware (`RelocationID(se, ae)` and `VariantOffset`), with VR using the SE ID. See [hooks](../hook).

**Adding code:** wrap new VR-only logic in `REL::Module::IsVR()`, never in `ENABLE_SKYRIM_VR`. The macro is always defined, so
it gates nothing. Never link a library that has a hard import on a VR-only DLL (`openvr_api.dll`), or the plugin fails to load on
SE and AE. The current build has no such import.

**Not unified:** [`../reference`](../reference) is frozen and still uses `EXCLUSIVE_SKYRIM_VR` for its own `IVirtualMachine`
layout. In this build the macro is undefined, so `reference` has the SE/AE layout and no VR patch. It is only installed when
`USE_REFERENCE_VM` is set in [`hooks.h`](../hook/hooks.h), which is off.

## Improvements/Changes

### Tasklet decoupling

Code: [`VM/VMWorkManager`](VM/VMWorkManager.h), with the `DIVERGENCE:` sites in
[`OpenVM.cpp`](VM/OpenVM.cpp).

**Vanilla:** the VM job runs `Update` as one set of jobs, then later runs every queued tasklet (one slice = up to 100
instructions) and waits for all of them before the frame continues. Script throughput is therefore bound to the frame rate by
both the `Update` maintenance (cleanup, suspend stack popping, non-tasklet native function messages) and the later `Tasklet`
jobs.

**Engine:** `OpenVM::PushTask` hands the tasklet to `VMWorkManager::QueueAsyncWork` instead of the `vmTasks` array. The manager
owns a pool of worker threads that run slices as soon as they are queued, independent of frames:

- **Workers:** half the machine's hardware threads, at least 1, at `THREAD_PRIORITY_BELOW_NORMAL`, so other game work
  takes precedence. The pool is created with the VM and lives as long as it does. The destructor stops the workers (the stop
  token also wakes parked ones), waits up to 200 ms, and leaves a worker that is still stuck in its work behind (detached, it
  stops when the work finishes). The VM is expected to live until the process ends, so this only runs at shutdown.
- **Fairness:** a slice that uses its whole instruction budget re-queues itself at the back of the queue.
- **Pausing:** `PendingWorkGuard` (RAII) pauses the work. From then on no worker starts new work, and the pause waits for the
  slices that are running to end. Pauses nest, and tasklets pushed while paused stay queued and run when the last guard is released.
  The UI side stops too: `ProcessUIWork` returns at once while paused. The guard is held around:
  - `DropAllRunningData`, for the whole function. It also discards every queued tasklet and UI message (`ClearAllPendingWork`).
  - `SaveGame` and `LoadGame`, as a fail-safe. The VM is normally frozen at this point.
  - `ReloadType`, as a precaution.
  - `DumpRunningStacksToLog`, so the stacks are not changing while they are printed.

  The wait is bounded at 200 ms and never hangs: a worker that is still running after that is logged, debug builds fail hard (a stall is a bug to fix where
  it happens), and release builds carry on. That worker parks as soon as its slice ends, it never takes work while the pause lasts. Nothing is killed,
  joined or respawned.

  Workers can pause as well (from inside their own slice, for example through a future API). A worker that pauses counts as stopped for the whole
  pause, so it never waits for itself and several workers pausing at once never wait for each other. A worker never waits on the UI thread (see
  [UI work and natives](#ui-work-and-natives-queue-model)), so the UI thread pausing and a worker pausing cannot block each other.

  `CleanupSave`, `CleanupObjects` and `MarkSaveInvalid` only touch temporary save data, and do not need it.
- **Lifetime:** `Process` holds a reference to its stack and tasklet until the slice ends. A stack handed off mid-slice (queued return or call, suspension) can be
  completed and freed by another thread before the slice unwinds, and a final queued return can free the tasklet itself.
- **Final returns on the worker:** vanilla queues the return of a stack's last frame as a message that `Update` pops, so the stack's object lock is only
  released on a later frame and stacks waiting on that object are woken one frame at a time. The final return of a `kNormal` stack with no callback now runs
  on the worker itself: `CodeTasklet::ReturnValueAndResumeCaller` calls `AttemptFunctionReturn` directly instead of `QueueReturn`. With no caller frame the lock
  exchange only releases the object lock and cannot fail, so the return always completes the stack (`CleanupStack` takes `runningStacksLock`). Waiters are woken
  at once, which lifts the roughly one-event-per-frame limit on a single object. Left on the queue: initialize/property-initialize stacks (they update the
  `initialized`/`remainingPropsToInit` bitfield, which must stay serialized), stacks with a callback (game code that may expect the update thread), and
  stacks that are freezing or frozen. There is no switch to turn it off.
- **Freezing** is unchanged: a stack freezes itself the next time it runs, and workers keep running during a freeze, so it
  still converges.

**What does not change:** calls to natives are still queued and executed by the VM's update path (see
[UI work and natives](#ui-work-and-natives-queue-model)). `vmTasks`, `TasksToJobs` and `UpdateTasklets` are no longer fed and
are empty no-ops (the game still calls them). These are kept as-is in case tasklets enter outside out control (SKSE mod interfering, although unlikely). In those cases, the foreign tasklets will run through the vanilla path once and naturally
migrate to the engine worker path

**Limits:** vanilla runs `Update` and the tasklets in separate phases; they now overlap, as do tasklets and other game
threads. Code that relied on that separation needs its own locking, as evidenced by the pause guards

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

### Array element stores

Code: `CodeTasklet::StoreVariable` (the `isArrayIndexed` branch, called by `HandleARRAY_SETELEMENT`) in
[`CodeTasklet.cpp`](BSScript/Internal/CodeTasklet.cpp).

**Vanilla:** before an indexed store, the code resolves the element, then holds the element's array to lock it for the write, but
it looks at the *element* (`destVariable->IsArray()`) instead of the array being indexed. An element never has an array type (arrays
hold ints, floats, bools, strings or objects, there are no arrays of arrays), so nothing is held and the element is written without
any lock. `ARRAY_GETELEMENT` and `ARRAY_FINDELEMENT` do lock the array they read, so a store racing a read on another thread can be
seen half-written (a `Variable` is a type tag plus a value), and nothing keeps the array alive while it is written.

**Engine:** the array that contains the element (the variable being indexed, which `GetVarFromArray` has just verified is a
non-None array) is held, and its lock is taken around the assignment, so a store takes the same lock as the readers and holds a
reference to the array for the duration.

**Limits:**
- Every `arr[i] = x` now takes the array's spin lock. The lock is recursive, and it is held while the old element value is
  released (which can drop an object reference).
- The array is read from the variable a second time after `GetVarFromArray` resolved the element. A different thread assigning
  that variable in between (a shared member or property array) could make the held array differ from the one the element
  pointer points into. This window is the same size as in vanilla and is not closed.
- Other element writers, such as the array natives, are unchanged.

### Integer division by -1

Code: `HandleIDIV` and `HandleIMOD` in [`CodeTasklet.cpp`](BSScript/Internal/CodeTasklet.cpp).

**Vanilla:** division by zero is checked, but `-2147483648 / -1` and `-2147483648 % -1` are not. The result does not fit in an int, the
CPU raises the same exception as for a division by zero, and the game crashes.

**Engine:** the division wraps around to `-2147483648`, as the other integer operations do, and the remainder is 0. All other results are
unchanged.

### Stack depth cap

Code: `AttemptFunctionCall` in [`VirtualMachine.cpp`](VM/OpenVM.cpp).

**Vanilla:** there is no limit on how deep a stack's frames can go. Runaway recursion is bounded only by the stack page
memory budget (an allocation that is refused suspends the stack until memory is available).

**Engine:** a call made when the stack already has 2,000 frames is refused. The error "Stack overflow - returning None" is
posted, and the call returns `None` to the caller exactly like any other failed call, so the caller carries on. A runaway
recursion therefore unwinds instead of growing memory without bound. The limit is a lenient, built-in version of what the
"Recursion monitor" mod does.

The check runs for every call that goes through `AttemptFunctionCall`, whether it comes from a tasklet worker or from the
VM's update path. It does not apply to frames rebuilt from a save, which are not created through a call.

### Stack memory policy

Code: [`Stack/Memory/SlabMemoryPagePolicy`](Stack/Memory), set in the `VirtualMachine` constructor.

**Vanilla:** every stack frame asks the page policy for memory. The default policy allocates a small page from the heap
(plus a zero-fill) per frame, behind one global lock, and frees it again on return. In practice almost every frame ends up
in its own page, so a stack N frames deep owns N pages, and every variable access and frame pop searches that page list.
Profiling the decoupled tasklets showed this frame handling cost about a tenth of all tasklet time.

**Engine:** the VM's page policy is replaced by one global `SlabMemoryPagePolicy`, focused on CPU time rather than memory:

- **One slab per stack.** A request of up to 2 KB is answered with a 2 KB page. The game's frame push places each following
  frame in the unused tail of that page, so a stack is normally a single page: calls and returns need no allocation, the
  frame page search is a single check, and a stack's frames sit next to each other in memory. A frame larger than 2 KB gets
  an exact-size page, and a stack that outgrows its slab continues in a second one.
- **Recycled slabs.** Freed slabs are zeroed and kept (up to 4096, 8 MB) for the next stack, so creating and ending a stack
  rarely reaches the heap. The policy's lock only covers a pointer pop/push and two counters.
- **Hard cap of 200 MB.** Sized for ~20,000 frames at 10 KB each. Beyond it allocations return `kOutOfMemory` and the stack
  waits for memory like vanilla. Frames rebuilt from a save are exempt so a save always loads.
- **Metrics.** `GetAllocatedBytes()` (bytes currently handed to stacks, including page headers) and
  `GetPeakAllocatedBytes()`, for future profiling.

The original `LoadGame` reads the same VM field, so stacks restored from a save use the slab policy as well.

**Limits:** memory per stack is larger than vanilla (a 2 KB slab vs ~128 bytes), 20,000 live stacks is about 40 MB. The game's
own policy object is no longer used: its memory statistic reads 0, and its overstress flag has no effect (the cap is far above
anything normal).

### Event-based stack suspension

Code: [`Stack/Suspension/SuspendedStackManager`](Stack/Suspension), with the `DIVERGENCE:` sites in
[`VirtualMachine.cpp`](VM/OpenVM.cpp) (`AttemptFunctionCall`, `AttemptFunctionReturn`,
`AttemptStackResume`, `ProcessResumeQueue`, `SuspendStack`, `PrepareForSave`, `DropAllRunningData`, `AllStacksFrozen`
and `DumpRunningStacksToLog`).

**Vanilla:** a stack that cannot continue is pushed onto one suspend queue: its call or return is waiting for an object to be
initialized, for another stack to release the object's lock, for memory, or for a native to be retried. Once per `Update`
the VM swaps the two queues and retries every entry (a full `AttemptFunctionCall`/`AttemptFunctionReturn`) until its 40%
share of the budget runs out. A stack that was waiting for a lock gets its next attempt a frame after the lock was freed at
the earliest, and profiling of vanilla showed almost every retry fails again (under 1% succeeded). Many events on one object
therefore resolve about one per frame, and the polling itself costs CPU.

**Engine:** `SuspendedStackManager` parks stacks by what they are waiting on, and wakes them from events:

- **Init waiters** are parked under the object they wait to be initialized, and all wake together once it is initialized
  and its lock is free. Stacks that lose the lock race then re-park as lock waiters.
- **Lock waiters** are parked under the object whose lock another stack holds, in arrival order. When the lock frees, the
  next one in line wakes (one at a time, the woken stack takes the lock itself). This covers return waits too (the caller's
  object is busy or not initialized).
- **Everything else** (out of memory, a native asking to be retried, initializer stacks that wait on object construction) is
  parked in a list that is retried every `Update`, like vanilla. The vanilla queues still exist and are still processed
  first, but they only hold stacks restored from a save, or flushed there for one (see Saves).
- **Parked stacks hold no lock.** A call that cannot go ahead (the callee is not initialized, its lock is taken, a retry) first releases the
  lock the stack holds on the caller's object, then parks or queues, so a waiter can never wait on a lock that a parked stack holds. The retry
  decodes the call again, and its first step takes the caller's lock back (a stack that loses that race parks as a lock waiter on the
  caller's object). The VR playroom parking is the exception: it parks before any lock work and keeps what the stack holds.
- **Events.** `AttemptFunctionCall` and `AttemptFunctionReturn` end by checking the objects whose lock they may have released
  (the caller's and the callee's), on exit from the function, and call `OnObjectFree` for the free ones. In `AttemptFunctionCall` the check
  is set up after the call information, None-object and invalid-object guards, so the exits before that (depth cap, VR playroom gate,
  caller re-lock, and those three failures) skip it. None of them releases a lock itself, and the three failures end in
  `AttemptFunctionReturn`, which has its own check. From that point it runs on every exit, including after the stack was parked or queued.
  A function call or return that finishes on a tasklet worker therefore wakes the next waiter right away, without waiting for a
  frame. One atomic counter of parked stacks gates the whole thing, so a call or return does nothing extra while nothing is
  parked.
- **Resume mode.** A wake resumes the stack in the same mode as the call that found the free lock. On a worker that is tasklet mode:
  a non-tasklet-callable native is queued for the VM's update path instead of running on the worker, and the resumed stack's
  tasklet is pushed (`StartScriptExecution`, or `kFunctionReturn` when the call completed synchronously). The update path
  keeps the vanilla behavior. The resume itself runs outside the manager's lock, so it may re-park.
- **Sweep.** `ProcessResumeQueue` ends with `SuspendedStackManager::Update`, which checks every parked object and retries
  the polling list. Releases that never raise an event are found here: latent natives (the game's and other plugins') that call
  `SetWaitingForLatent` (hooked, see [Latent calls](../hook/README.md#latent-calls)), results delivered through `ReturnFromLatent` (see below), a pending reset being unlocked, and an
  initialization that finished outside a function return. They
  cost up to a frame, as in vanilla. The sweep has no budget, its cost scales with the number of parked objects.
- **No wakes from `ReturnFromLatent`.** The game and plugins call it from other threads, some while holding their own locks, and
  it holds `runningStacksLock` itself. A waiter resumed there could run its native under all of those locks, so it passes
  `a_wakeWaiters` false to `AttemptFunctionReturn` and leaves the freed objects to the sweep.
- **Wake depth limit.** A woken stack whose call completes at once frees the object again and wakes the next waiter from inside its resume, so a long queue
  could nest as deep as it is long. Wakes nest at most 50 deep per thread; waiters past that stay parked and the `Update` sweep resumes them (one per free
  object per frame, the same pace as before the events existed). That is up to 50 stacks resumed from one event in the extreme case, against one per frame in vanilla.
- **Waiters hold no locks.** A stack that cannot lock the next object has already given back the one it held, so waking in any
  order cannot deadlock. Before waiting for initialization, release the caller so the initializer can return to it.
  Reacquire the caller before decoding a retry. A deferred native call drops any separate receiver lock because
  the retried instruction can select a different receiver.

**Saves:** the original `SaveGame` and `LoadGame` are still used, so saves stay compatible with and without the mod, and they read
suspended stacks from the VM's original suspend queues. So `SaveGame` first moves every parked stack back into those queues
(`PrepareForSave`) with its state and call query untouched. After the save, or after a load, the stacks are retried through the
vanilla queue and re-park themselves in the manager when they still cannot run. `DropAllRunningData` clears the manager, and the
freeze check, the statistics and `DumpRunningStacksToLog` count its stacks (the dump moves them to the polling list, `Update`
sorts them back).

**Limits:**
- **Order.** Stacks on the same object resume in arrival order (vanilla popped its overflow array last-first). The order across
  objects follows the hash map, so it is not deterministic between runs, where vanilla was.
- **Handoff, not holder.** The change removes the polling and the idle gap after a release. A holder that itself needs frames
  to make progress (non-tasklet natives, latent calls) still hands the lock over at that pace.
- **First waiter.** A call or return that fails on a worker still goes through the VM's message queue, and registers on the next
  `Update` (except the return of an [aborted call](#aborted-calls-on-a-worker), which is parked right away). A lock released before that has nobody parked to wake, so the first waiter of a burst can still wait a frame.
- **Lifetime.** Parked stacks and their objects are strongly referenced by the manager until they resume.

### Aborted calls on a worker

Code: the end of `AttemptFunctionReturn` in [`VirtualMachine.cpp`](VM/OpenVM.cpp).

**Vanilla:** a call that is aborted before its frame is pushed (method not found, bad arguments, and so on) returns `None` to the
caller with `a_frameCompleted` false, so that no frame is popped. When the caller's object cannot be locked at that moment and the
call came from a tasklet, the return is queued as a function message. Queued returns are always processed with
`a_frameCompleted` true, so the *caller's* frame is popped instead, and the rest of the calling function silently never runs.

**Engine:** only completed frames use the message queue. The return of an aborted call is parked in the `SuspendedStackManager` as
`kWaitingOnOtherStackForReturnNoPop`, the state the update path already uses for this case, and the caller continues once its
object is free.

### UI work and natives (queue model)

Code: [`VM/VMWorkManager`](VM/VMWorkManager.cpp) (`ProcessUIWork`, `QueueUIWork`), and `Update`, `AttemptFunctionCall` and `QueueFunctionCall` in
[`OpenVM.cpp`](VM/OpenVM.cpp). Measurements: [`docs/NativeCallPerformance.md`](../../docs/NativeCallPerformance.md).

**Vanilla:** a native that cannot be called from tasklets (most gameplay natives, they are only safe on the update thread)
is queued as a function message. The stack waits, the message loop of `Update` runs the call, and the stack's tasklet
is pushed again. A stack gets one such call per `Update`, about one per frame.

**Engine:** the same shape, with the queue owned by `VMWorkManager` and a short wait added to the message loop, so a stack can make many such calls per frame.
- **Every native is game-bound.** `AttemptFunctionCall` treats a function as callable from a tasklet only when it is not a native (`!GetIsNative()`). The tasklet-callable
  flag that SKSE plugins set is no longer used for natives. Script functions keep running on workers. This includes the auto-property accessors (`AutoPropGetFunction` /
  `AutoPropSetFunction`), which are natives too and are queued like any other for now. Tiered execution speed
  ([#45](https://github.com/Nightfallstorm/OpenPapyrus/issues/45)) is the planned fix: it lets safe natives, and these accessors, stay on workers.
- **A worker never waits for a native.** A call from a tasklet (T mode) to a native is stopped once the function is resolved, before the arguments are checked and before a frame is pushed. It gives the callee's lock back
  (`releaseTakenLock`), queues the call as a
  function message (`QueueFunctionCall`, which calls `VMWorkManager::QueueUIWork`) and returns `kStalled`. The tasklet parks and the worker goes back to the pool. The same happens
  for a T mode call on a thread that is not a worker (`PapyrusVM.ShallowClone` returns its clone in T mode on the update thread).
- **`ProcessUIWork`.** `Update` calls it last, with what is left of the budget after the other phases. It pops messages in queue order and runs them with `AttemptFunctionCall(..., false)`
  (update mode, the native runs inline) and `AttemptFunctionReturn(..., true, false)`. A finished native resumes its stack: the stack's tasklet is pushed back to the workers.
  - **The wait.** When the queue runs dry it keeps polling for more for up to 100 us (`UIWork::kMaxIdleMicroseconds`) after the last message, with a growing back-off, and stops at 95% of the budget. A
    worker that got its result needs to wake up, run its next slice and queue its next call, and a call that arrives inside the wait runs in the same `Update` instead of waiting a frame.
  - **When it does nothing.** It returns at once while the work is paused, and when nothing is queued at the start (so an idle VM costs nothing). It checks for a pause before every message, so
    a native that pauses the work (`ReloadType`) ends the loop after itself, and the rest stays queued.
  - **The queue.** A mutex and a `std::queue` hold the messages, and an atomic count mirrors the size, so polling and `GetPendingUICount` never take the lock. `TakeAllUIWork` empties the queue
    for code that has to filter it (the object table load drops the messages of objects that already existed, see Saves below).
- **Re-entrancy.** A native run during `Update` can run `Update` again ([#26](https://github.com/Nightfallstorm/OpenPapyrus/issues/26)). Verified path (AE 1.6.1170):
  `Game.ServeTime` calls `PlayerCharacter::ServePrisonTime`, which on its second call autosaves when `bSaveOnWait` is on (the default), and the autosave
  (`Save_Impl`) freezes the VM through `SkyrimVM::Freeze`, which calls `ProcessRegisteredUpdates` and so `Update`. Vanilla does the same from its message loop. `ProcessUIWork` keeps no state
  outside the call, so the nested pass just takes more messages. The save itself does not wait for tasklets here: the calling stack is counted as running but in none of the totals
  `AllStacksFrozen` adds up, so the VM does not reach `kFrozen` and the game's save wrapper marks the save invalid instead of calling `SaveGame`.
- **Saves.** The messages are saved and loaded in vanilla's layout (a count, then each message), so saves stay compatible with and without the mod. The save writes the messages in queue order
  and registers their strings first (`SaveUIStrings`). The load reads them after the object table, so the object table load only sees the messages that binding objects queued.

**Why every native:** NiOverride (RaceMenu/skee) was the canary. In a Skyrim VR run, `NiOverride.UpdateNodeTransform` ran on a worker, 39
seconds after the process started and while the update thread was running a burst of `Is3DLoaded` and `Actor.IsEquipped`
calls, and crashed in game code (a null pointer read in the node/skeleton update, reached through `skeevr.dll`). Moving only
NiOverride to the update thread stopped the crash in the next run (one run, not proof). Other plugin natives that touch
actors, 3D or menus (`UI.Invoke*`, the `Game` tint mask setters, `ColorForm.SetColor`, VRIK slot setters) could break the same
way, and a list only covers what has already been seen crashing, so the rule is all natives, as a catch-all. A native that is safe in vanilla
only ever runs in a context vanilla already used for natives that are not tasklet-callable (the update thread, in update mode).

**Performance** (one run each, Proton, 240 FPS, a loop of `Game.GetPlayer()`; details and the other models in [`docs/NativeCallPerformance.md`](../../docs/NativeCallPerformance.md)):

| Calls | Vanilla | Engine (queue model) |
|---|---|---|
| One script, 20,000 calls | ~80 s (extrapolated, about one call per frame) | 0.33 s (16 us per call) |
| 16 scripts x 10,000 calls | ~40 s (extrapolated) | 1.47 s (9 us of update time per call) |

Vanilla gets one non-tasklet native call per script per frame, so the engine is about 27x to 244x faster for a loop of natives. The update thread is the limit: the calls of all scripts share it. An
earlier design (workers handed their calls to the update thread inside `Update` and waited for them, the "update window") was up to 2.8x faster than this for that loop, and was dropped for the simplicity of
this one (no request list, no worker that can wait on the update thread, and a saved state that matches vanilla). It is kept on a separate branch.

**Limits:**
- **Natives run closer together than in vanilla.** A stack's second native can run microseconds after its first, in the same `Update`. Vanilla never does (one native per stack per frame, and a member native
  holds its object's lock while it waits in the queue). Scripts depend on that spacing without knowing: they start something the game finishes later and then poll for it, they respond to an event one call later than
  the game processed it, or they call a native that only queues its work (`Actor.RemoveSpell`, `EffectShader.Play`, `Actor.StopCombat`, `Debug.SendAnimationEvent`, `UI.OpenCustomMenu`, `Actor.EquipItem` and
  the like) and then a second native that touches the same state. An earlier build had a compatibility helper that put a frame between such natives. It was removed, and nothing replaces it yet. Tiered
  execution speed (#45) is the planned fix.
- **SKSE storage natives on a save ([#29](https://github.com/Nightfallstorm/OpenPapyrus/issues/29)).** `ModEvent.*`, `UICallback.*` and `SpawnerTask.*` used to run on workers, so a script that builds an event from
  several calls did not wait in between. They are queued like every other native now, so a stack can sit in the queue while SKSE holds its unsent event under the stack's ID, which is what crashed SKSE when a save looked that
  stack up (the bug is in SKSE). Not tested since the change.
- The update thread is the limit for native-heavy scripts, and a worker that wakes slowly (a busy machine, or Windows thread wake-ups, which were not measured) makes each call cost more than in the measurements above.

### Array comparison lock order

Code: `CompareVariables` in [`CodeTasklet.cpp`](BSScript/Internal/CodeTasklet.cpp).

**Vanilla:** comparing two arrays locks the left one, then the right one. Two stacks comparing the same arrays in opposite order
(`a == b` and `b == a`) can each take one lock and wait for the other forever, which hangs the game.

**Engine:** the two locks are taken in address order, so every thread takes them in the same order. The comparison is unchanged.

### Missing type references

Code: `ConvertVariableType` in [`LinkerProcessor.cpp`](BSScript/LinkerProcessor.cpp).

**Vanilla:** the first script that references a class which cannot be loaded (a framework mod that is not installed,
say) creates an empty type entry for it and queues it for linking. A script that links before that entry is processed keeps
a pointer to it. When the entry is processed the load fails and the entry is marked invalid in place, so the script stays
valid and keeps running: variables of that type hold `None`, a cast to it quietly gives `None`, and the rest of its logic
is unaffected. A script that links *after* the entry is invalid hits a check in `ConvertVariableType` that fails the
conversion, and any failed conversion (a function's return, parameter or local type, a variable, a property) marks the
whole script invalid: all its functions, variables and properties are lost, not only the ones that mention the type. Which of
the two scripts survives comes down to which one loads first.

**Engine:** the check is removed. A script that references an already invalid type gets the same type the earlier script
holds, links as valid and keeps all its functions, variables and properties. Both scripts behave identically: variables of
the type hold `None`, casts to it give `None` without an error, a method call on such a variable gives the usual "Cannot call
on a None object" error, and a static call to the type logs "Static function ... not found" and returns `None`. Only the
logic that uses the missing type fails, and it fails gracefully.

**Limits:** a script that extends a missing type is still marked invalid, because it cannot exist without its parent. The
"Unable to link type of ..." errors for variables, properties and function types no longer appear for this case. Scripts that
vanilla would have silently disabled now load and run, so their errors show up where they use the missing type instead of at
link time. The missing class itself is still logged once when it is processed.

### Argument validation message

Code: `ValidateSignatureAndFixupNones` in [`VirtualMachine.cpp`](VM/OpenVM.cpp), helpers
`ConvertFunctionToString` and `ConvertArgsToTypesAsString` in [`Util.cpp`](BSScript/Util.cpp).

**Vanilla:** a call whose arguments are rejected logs a stack error that does not name the function: "Incorrect number of
arguments passed. Expected N, got M." for a count mismatch, or "Type mismatch for argument N.".

**Engine:** the validation itself is unchanged (same checks, same result). The error is reported with proper function name
and expected/differ types, to make the error more clear

```
Function <Class>.<Name>(<type> <param>,<type> <param>) received incompatible args. Received arg types (<type>,<type>)
```

For object arguments the type is the script type of the object actually passed (a null object shows the type it was
converted to), for arrays the array type, otherwise the variable type.

**Limits:** the "Passing NONE to non-object argument N." warning is unchanged and is still logged per argument as it is
found. The received types are read when validation exits, so a `None` argument that was already converted to a typed `None`
for an object parameter is listed as that parameter's type.

### Missing functions and parents

Code: `DispatchStaticCall` and `AttemptFunctionCall` in [`VirtualMachine.cpp`](VM/OpenVM.cpp).

**Vanilla:** two lookups are used without checking them, and crash the game when they find nothing:
- `DispatchStaticCall` (how the game and plugins call a global function) calls the function it looked up, even when the class has no
  such function. A class that failed to link behaves the same on every call after the first.
- The error messages of `AttemptFunctionCall` print the name of the object's type, even when the type is missing. That is the case
  for a parent call from a script without a parent.

**Engine:** `DispatchStaticCall` logs "Static function X not found on object Y, call ignored." and returns false. The error messages
print `<unknown object>` for a missing type, and the call returns `None` like any other failed call.

### Stack ID 0 reserved

Code: `CreateStack` in [`VirtualMachine.cpp`](VM/OpenVM.cpp).

**Vanilla:** `nextStackID` starts at 0 and is reset to 0 when the running data is dropped (load, new game), so the first stack
created afterwards gets ID 0. A loaded save also restores whatever `nextStackID` it was written with.

**Engine:** `CreateStack` never hands out ID 0. If the counter is 0 it moves to 1 before creating the stack, and the search
for the next free ID also skips 0 if the counter ever wraps around. Stacks that are loaded from a save keep their saved IDs
(including a saved ID 0), because loading recreates them with `CreateStackImpl` directly.

**Why:** `PapyrusVM.ShallowClone` returns 0 to the clone and the clone's stack ID to the original stack. A clone with ID 0
would make the original believe it is the clone and run the clone's branch.

**Limits:** a stack restored from a save with ID 0 can still exist, but it is never a clone (clones are created through
`CreateStack`). The IDs of stacks created after a reset are shifted by one compared with vanilla; nothing stores or relies on
specific IDs other than the save, which records whatever IDs exist.

### Thawing after a save or load

Code: `AttemptStackThaw` in [`VirtualMachine.cpp`](VM/OpenVM.cpp).

**Vanilla:** a frozen stack must take its object's lock again before it runs. When another stack holds that lock, the function still
reports success, so `ProcessResumeQueue` removes the stack from the frozen list without resuming it, and the script never runs again.
Stacks that do thaw keep `freezeState` at `kFrozen`.

**Engine:**
- A stack that cannot take the lock stays in the frozen list and is retried on the next `Update`. Object locks are not restored by a
  load and the workers start running thawed stacks while the rest are still being thawed, so this is easier to hit here than in vanilla.
- A thawed stack is set back to `kUnfrozen`. Vanilla only ever checks for `kFreezing`, but the
  [final return on a worker](#tasklet-decoupling) and `PapyrusVM.ShallowClone` check for a frozen stack too.

### VR playroom parking

**VR only** (the code is in every build; it is gated by `REL::Module::IsVR()` and does nothing on SE/AE). Code: `VR::IsPlayroomActive` / `ResetPlayroomEntered` in [`VRPlayroom.cpp`](VRPlayroom.cpp),
the gate at the top of `AttemptFunctionCall` and the stack count in `ProcessResumeQueue` in
[`VirtualMachine.cpp`](VM/OpenVM.cpp), and `kWaitingPlayroomVR` / `waitingPlayroomVRStacks` in
[`SuspendedStackManager`](Stack/Suspension/SuspendedStackManager.cpp). The hook that resets the state is in
[`hooks.h`](../hook/hooks.h) (`ReturnToMainMenuHook`).

**Vanilla:** with `bLoadVRPlayroom` enabled, the player is loaded into the VR Playroom, a real world/session that can be
navigated before the real game session loads. Mod scripts cannot tell it apart from the real session and run as if it was,
which subtly breaks them.

**Engine:** while the playroom is active, every script that is not part of the playroom is parked.
- **Active state** (`IsPlayroomActive`): not active when `bLoadVRPlayroom` is off. Otherwise active from the moment the game
  starts (and again after returning to the main menu) until the playroom has been entered *and* the player has left it. The
  entered state is tracked because quests, including the playroom quest, start before the game flags that the player is in the
  playroom. `ReturnToMainMenuHook` resets the entered state when the game returns to the main menu.
- **The gate:** `AttemptFunctionCall` checks it right after the call depth cap. A stack is a playroom stack when any frame's
  owning function belongs to a type whose name contains `vrplayroom` (case-insensitive). A stack with no frame yet is judged by
  the script type in its call query. Everything else gets `state = kRetryCall` and is parked with `SuspendReason::kWaitingPlayroomVR`
  (`FunctionCallStatus::kStalled`).
- **Parking:** the parked stacks sit in their own queue in `SuspendedStackManager` (counted in the suspended stack total).
- **Unparking:** once the playroom is no longer active, each `SuspendedStackManager::Update` resumes up to 25 of them
  (`AttemptStackResume` retries the call, which now passes the gate). If the playroom becomes active again, they park again.
- **Counts and saves:** while the playroom is active, `ProcessResumeQueue` reports 0 suspended stacks, so the large-suspended-stacks
  warning and its stack dump are not triggered by the intentional parking. `ExtractAllSuspendedStacks` includes the playroom queue,
  so `DropAllRunningData` and `PrepareForSave` handle these stacks like any other parked stack.

**Limits:**
- Only function calls are gated. A stack that is already running continues until its next call, and completions of latent
  natives still return normally.
- The match is by script type name only. A playroom script that does not contain `vrplayroom` in its type name is parked too, and a
  mod script that does contain it is let through.
- Parked stacks stay alive for as long as the playroom is active (events keep creating new ones, each holding its frames) and
  while any are parked, calls and returns take the slower `OnObjectFree` path because the suspended count is not 0.
- If `bLoadVRPlayroom` is on but the playroom is never entered, non-playroom scripts stay parked until it is.
- Stacks that resume after the playroom ends are expected to be dropped by the reload of the real world, which has not been
  verified yet. The unpark rate is 25 stacks per `Update` (`MAX_MISCELLANEOUS_STACKS_TO_TRY`, counted apart from the misc queue's 25).
- `hasEnteredPlayroom` is a plain `bool` shared between threads, and the two game addresses (`isInPlayroom`, `bLoadVRPlayroom`)
  and the hook target are fixed VR offsets.
- Not exercised in a run yet.


### Round-robin cleanup

Code: `RoundRobinCleanup` (anonymous namespace), used by `ProcessObjectCleanup` and `ProcessArrayCleanup`, in
[`VirtualMachine.cpp`](VM/OpenVM.cpp).

**Vanilla:** each `Update` sweeps `objectsAwaitingCleanup` and `arrays` round robin (5% of the budget each), starting at a saved
cursor and erasing every entry whose predicate accepts it. The cursor only advances when an entry is *kept*, and the sweep ends when
the cursor is back at the saved cursor. After an erase at the starting position the cursor still equals the saved one, so the sweep
stops after that single erase and the rest of the budget goes unused. A long list therefore drains at one entry per `Update` while
entries keep piling up behind the cursor. This is the same bug the GC Bug Fix mod patches.

**Engine:** the sweep counts the entries still to examine instead of comparing against the saved cursor. It starts with the list's
size, and every step examines the entry at the cursor: the last entry takes the place of an erased one like in vanilla (examined next),
a kept entry advances the cursor, and the cursor wraps at the end. The sweep stops after as many steps as there were entries at the
start (an entry before the saved cursor can be left for the next sweep that way), when the list becomes empty, or when the time
budget runs out (unchanged; a budget of 0 or less is unlimited). The cursor is saved for the next call as before.

**Why:** a sweep that stops after one erase can not keep up when more than one entry per frame becomes garbage (the engine's own
per-frame cleanup had re-created the vanilla bug). Because the saved cursor is no longer compared, an erase cannot
end the sweep early either.
