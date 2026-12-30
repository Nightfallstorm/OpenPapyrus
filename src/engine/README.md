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

- **Workers:** half the machine's hardware threads, between 1 and 6, at `THREAD_PRIORITY_BELOW_NORMAL`, so other game work
  takes precedence. The pool is created with the VM. The VM's destructor first runs `DropAllRunningData` (barrier, queue
  emptied), and the workers are joined when `taskletManager` is destroyed: after `newStackCalls`, `compatibilityHelper`, `updateRequests` and
  `suspendedStackManager` (members go in reverse order), before the vanilla members.
- **Fairness:** a slice that uses its whole instruction budget re-queues itself at the back of the queue.
- **Execution barrier:** `TaskletManager::StopExecution` (usually through `TaskletExecutionGuard`) stops workers from
  picking up new tasklets and blocks until the running slices finish. Holds nest, and tasklets pushed while halted stay
  queued and run when the last hold is released. The barrier is held around:
  - `DropAllRunningData`, for the whole function. It also discards every queued tasklet (`ClearAllTasks`).
  - `SaveGame` and `LoadGame`, as a fail-safe. The VM is normally frozen at this point.
  - `ReloadType`, as a precaution.
  - `DumpRunningStacksToLog`, so the stacks are not changing while they are printed.
  The wait for running slices is bounded at 5 seconds. The VM is frozen before any of these run, so a slice still running after that is stuck (a native that never
  returns, normally one waiting on a lock the caller holds). That is fatal: the failure is reported in an error dialog and the process is terminated.
  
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

**What does not change:** calls to functions that cannot be called from tasklets are still queued and executed by the VM's
update path, so those still follow the update cadence, except for the calls a worker hands to the update thread while
`Update` runs (see [Update window](#update-window)). `vmTasks`, `TasksToJobs` and `UpdateTasklets` are no longer fed and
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

Code: `AttemptFunctionCall` in [`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp).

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
[`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp) (`AttemptFunctionCall`, `AttemptFunctionReturn`,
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
- **Events.** `AttemptFunctionCall` and `AttemptFunctionReturn` end by checking the objects whose lock they may have released
  (the caller's and the callee's), on exit from the function whatever the outcome, and call `OnObjectFree` for the free ones.
  A function call or return that finishes on a tasklet worker therefore wakes the next waiter right away, without waiting for a
  frame. One atomic counter of parked stacks gates the whole thing, so a call or return does nothing extra while nothing is
  parked.
- **Resume mode.** A wake resumes the stack in the same mode as the call that found the free lock. On a worker that is tasklet mode:
  a non-tasklet-callable native is queued for the VM's update path instead of running on the worker, and the resumed stack's
  tasklet is pushed (`StartScriptExecution`, or `kFunctionReturn` when the call completed synchronously). The update path
  keeps the vanilla behavior. The resume itself runs outside the manager's lock, so it may re-park.
- **Sweep.** `ProcessResumeQueue` ends with `SuspendedStackManager::Update`, which checks every parked object and retries
  the polling list. Releases that never raise an event are found here: latent natives (the game's and other plugins') that call
  `SetWaitingForLatent`, results delivered through `ReturnFromLatent` (see below), a pending reset being unlocked, and an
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

Code: the end of `AttemptFunctionReturn` in [`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp).

**Vanilla:** a call that is aborted before its frame is pushed (method not found, bad arguments, and so on) returns `None` to the
caller with `a_frameCompleted` false, so that no frame is popped. When the caller's object cannot be locked at that moment and the
call came from a tasklet, the return is queued as a function message. Queued returns are always processed with
`a_frameCompleted` true, so the *caller's* frame is popped instead, and the rest of the calling function silently never runs.

**Engine:** only completed frames use the message queue. The return of an aborted call is parked in the `SuspendedStackManager` as
`kWaitingOnOtherStackForReturnNoPop`, the state the update path already uses for this case, and the caller continues once its
object is free.

### Update window

Code: [`Tasklet/TaskletUpdateWindow.h`](Tasklet/TaskletUpdateWindow.h), with the `DIVERGENCE:` sites in
[`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp) (`Update`, `ProcessMessageQueue`, `ProcessUpdateWindow`,
`AttemptFunctionCall`, `RunNativeOnUpdateThread`).

**Vanilla:** a native that cannot be called from tasklets (most gameplay natives, they are only safe on the update thread)
is queued as a function message. The stack waits, `ProcessMessageQueue` runs the call during `Update`, and the stack's tasklet
is pushed again. A stack gets one such call per `Update`, about one per frame.

**Engine:** while `Update` runs, a tasklet worker hands these calls to the update thread instead of queueing them, so one stack
can make hundreds per frame (5-10 microseconds per call for the light natives).

- **Window.** `Update` opens it before any process loop runs and runs `ProcessMessageQueue` last. After the unchanged message
  loop, `ProcessUpdateWindow` serves the handed-over calls, then closes the window. It stops after 95% of the Update budget
  left, or after `kMaxIdleMicroseconds` (50 us) without a call.
- **Hand-over.** The worker validates the call and pushes its frame as usual, pushes a request onto a lock-free queue (one atomic
  head, requests live on the worker's stack) and waits. The update thread runs the native in update mode and releases the
  worker, which continues inline as for a tasklet-callable native.
- **Close.** A request still unserved at close fails with `kFailedRetry`: the worker pops the frame and parks the stack, and
  the next `Update`'s resume phase runs the call on the update path. A push after the close is refused and uses the queue path.

The update thread never hands over to itself. `a_callingFromTasklets` is not enough to tell: `PapyrusVM.ShallowClone` runs on the update
thread and returns its clone in tasklet mode, which can wake a waiter in the same mode. The hand-over therefore also requires
`TaskletManager::IsWorkerThread`, and a tasklet-mode call from any other thread is queued as in vanilla.

- **Re-entrancy.** A native run during `Update` can run `Update` again ([#26](https://github.com/Nightfallstorm/OpenPapyrus/issues/26)). Verified path (AE 1.6.1170):
  `Game.ServeTime` calls `PlayerCharacter::ServePrisonTime`, which on its second call autosaves when `bSaveOnWait` is on (the default), and the autosave
  (`Save_Impl`) freezes the VM through `SkyrimVM::Freeze`, which calls `ProcessRegisteredUpdates` and so `Update`. Vanilla does the same from its message loop. Opening an
  open window keeps its pending requests, closing a closed one does nothing, and the outer `ProcessUpdateWindow` stops when it finds the window closed underneath it.
  The save itself does not wait for tasklets here: the calling stack is counted as running but in none of the totals `AllStacksFrozen` adds up, so the VM does
  not reach `kFrozen` and the game's save wrapper marks the save invalid instead of calling `SaveGame` (whose barrier would wait on that worker and time out).

**Limits:** calls handed over before the serving phase wait for it, and messages workers queue during the window (returns)
wait for the next `Update`. Latent natives are handed over like any other: after `kInProgress` the worker backs out without
touching the stack or tasklet, which is what makes a completion that arrives while the worker unwinds (a plugin callback returning its
result synchronously, or another thread; the tasklet is re-pushed) safe, so nothing may be added there that touches shared state. An `Update` with nothing handed over
still waits up to `kMaxIdleMicroseconds`. Nothing may wait for tasklets (`TaskletExecutionGuard`) while the window is open: a
worker waiting on a handed-over call counts as running, so the wait would hit the 5 second timeout. The barrier users assume
`Update` is not running alongside them.

### First native of a new stack

Code: [`Stack/NewStackCallQueue`](Stack/NewStackCallQueue.h), with the `DIVERGENCE:` sites in [`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp)
(`Update`, `QueueFunctionCall`, `PopNextFunctionMessage`, `AttemptFunctionCall`, `CreateStack`, `PrepareForSave`, `DropAllRunningData`).

**Vanilla:** `Update` takes an event out of the message queue and only sets its script function up. The code runs in the tasklet jobs after `Update`, so
the first native it queues runs in the next `Update` at the earliest. By then the game is done with the rest of the frame in which it sent the event.

**Before:** the [update window](#update-window) let a worker start the function and hand its first native over in the same `Update`. When the game starts a
dialogue, one function sends the begin event of the first line and queues the message that opens the Dialogue Menu, which is handled after `Update`. The first native of the
fragment then ran before the menu was open, and what a script or plugin resets when the menu opens was lost ([#59](https://github.com/Nightfallstorm/OpenPapyrus/issues/59)).

**Engine:** a stack is new when it was created since the last `Update` ended. A native its script calls is not handed over, it takes vanilla's way: the function
message queue. Workers fill that queue while `Update` still empties it, so the calls of new stacks are kept apart and join it when the next `Update` starts.
- **Only the start waits.** The waiting call is released when the next `Update` starts, and the stack is not new anymore by then. All later natives use the update window.
- **What does not wait:** a native the game starts directly (no script frame), script functions, and natives that vanilla runs on tasklets. The last two do wait if they
  have to be queued anyway, because their object is locked or not initialized. Vanilla queues them for the next `Update` as well.
- **Bursts.** The waiting calls are served in order, before the rest of the message queue and within its budget. There is no limit per `Update` other than the budget.
- **New stacks** are recognized by the range of stack IDs handed out since the last `Update` ended. A waiting call is released by the start of an `Update` and never by
  its ID, so a stack from a save with an unusual ID cannot get stuck.
- **Counts and saves.** The calls are counted as function messages (freeze check and statistics), and are moved to the vanilla queue before a save.

**Limits:**
- An event whose handler calls natives finishes up to one `Update` later than before.
- What counts is when the stack was created, not when its script starts. A stack created before the last `Update` ended (sent during its update window, left over by the
  budget, or parked on an object lock) does not wait again: its first native can run in the `Update` that starts it, where vanilla needs one more. The rest of the frame
  in which the event was sent is over in these cases too.
- The waiting calls go before messages that the budget left over from the last `Update`. Vanilla has one queue and serves those first.
- Stacks restored by a load can count as new until the first `Update` after it has ended, and then wait once.
- A clone from `PapyrusVM.ShallowClone` is a new stack too, so its first native waits as well.
- A re-entrant `Update` during a freeze (the known case, see [Update window](#update-window)) does not touch this queue. One without a freeze would count as an `Update`
  of its own and could release a first native while the outer one still runs.

### Compatibility helper

Code: `Engine::CompatibilityHelper` in [`Compatibility/CompatibilityHelper.cpp`](Compatibility/CompatibilityHelper.cpp) (see its [README](Compatibility/README.md)). The
decision is made in `ServeUpdateRequests`, calls run directly on the update thread are noted in `AttemptFunctionCall`, and `Update` clears the per-`Update` state
at its start (`MarkUpdateStart`), all in [`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp).

**Vanilla:** a stack's non-tasklet natives run in the message loop, one per `Update`, and a member native holds its object's lock while it waits in the queue, so two
natives on one object never run in the same `Update` either. Scripts depend on the spacing without knowing: they start something the game finishes later and then poll
for it, they respond to an event one call later than the game processed it, or they call a native that only queues its work and then a second native that touches the same
state.

**Engine:** the [update window](#update-window) serves many natives inside one `Update`, microseconds apart, so the second call can land before the game has finished the first.
Three families of scripts were found that break. The helper puts a frame between a native that defers its work and whatever follows it on the same stack or object,
and leaves everything else at full speed. Reference mode is unaffected.

**Rule:** `GetDeferredFunctions` lists the natives that defer their work, by declaring class and function name (`BSFixedString` equality, the string pool ignores case).
Each entry is marked SKSE (read in the SKSE source), Verified (broke a script, below) or Inferred (found by a scan, not confirmed).
- When a listed function runs on the update thread (served in `ServeUpdateRequests`, or inline in `AttemptFunctionCall`), `NoteFunctionCall` records its stack and the
  handle of the object it was called on.
- The update thread asks `IsBlockedForUpdateWindow` before it runs a handed-over native. The call is blocked when its stack is recorded or the object it is called on is
  recorded, whatever the native. Script functions and natives flagged tasklet-callable are never blocked.
- `MarkUpdateStart` clears both records at the start of every `Update`.

A blocked call is not run: the request completes with `kFailedRetry`, the worker
pops the frame, releases the lock it took and parks the stack (`kRetryCall`, `SuspendReason::kOther`). The synchronous sweep (`SuspendedStackManager::Update(false)`, the end
of `ProcessResumeQueue`) retries it on the update thread with `a_callingFromTasklets` false, so it runs inline in the next `Update`. That path asks again
(next paragraph). With the window closed the call takes the queue path, which also lands in a later `Update`.

**Calls the update thread runs itself.** A stack that waited for an object lock can be woken on the update thread in the same `Update` its last deferred native ran in, and its next
native then runs inline in `AttemptFunctionCall`. That path asks `IsBlockedForUpdateWindow` as well, otherwise `UnequipItem` then `EquipItem` can still land in one `Update`, or a second
stack can act on an object whose deferred call has not been applied yet. A blocked call goes to the end of the retry list. The records are cleared every `Update` and the list is
served in order, up to 25 stacks per `Update` (`MAX_MISCELLANEOUS_STACKS_TO_TRY`), so every waiting call gets its turn. Many stacks that make
deferred calls on one object at once therefore run one per `Update`, about like vanilla.

| Family | Verified entries | Why |
|---|---|---|
| Started, then polled | `UI.OpenCustomMenu`, `Actor.OpenInventory`, `ShowBarterMenu`, `ObjectReference.Activate`, `PlaceAtMe`, `Game.FastTravel`, `DrawWeapon`, `SheatheWeapon`, `Debug.SendAnimationEvent`, `Scene.Start` | Polled with `UI.IsMenuOpen`, `Utility.IsInMenuMode`, `ObjectReference.IsInDialogueWithPlayer`, `GetAnimationVariable*`, `ObjectReference.GetOpenState`, `Is3DLoaded` or `Scene.IsPlaying`. The readers are not listed: the poll is delayed because its stack (or object) is recorded, so it cannot see the state before the game starts it. Nothing polls `Game.FastTravel`: it only stores the destination, and `RPDefault_CarriageSystem` compares the player's `GetCurrentLocation` with it once, right after the call. Broke The Book of Origins (`UI.OpenCustomMenu` then `While UI.IsMenuOpen`) |
| Animation event responses | `Debug.SendAnimationEvent` | `SendEvent` queues an `OnAnimationEvent` handler, so it starts in the `Update` after the game fired the event. In vanilla each of its natives then runs a frame apart. In the engine a handler that sends an input event straight away does it in the handler's first `Update`. The attack buffer closes at `AttackWinEnd`, and an `attackStart` sent that early is dropped (second swing 0/4, vanilla 4/4) |
| Pairs on one object | `Actor.StopCombat`, `Kill`, `KillSilent`, `EndDeferredKill`, `RemoveSpell`, `AddSpell`, `RemovePerk`, `AddPerk`, `EquipItem`, `UnequipItem`, `UnequipItemSlot`, `UnequipAll`, SKSE's `EquipItemEx`, `UnequipItemEx`, `EquipItemById`, `EffectShader.Play`, `VisualEffect.Play` | After one of these runs on an object, later handed-over natives on that object or from that stack wait for the next `Update` (below). `StopCombat` only sets a flag that the combat update reads later in the frame, so a `StartCombat` right after it is ended with the old fight (`DGIntimidateAliasScript`). A kill is queued, so whatever is done to the body right after it would still see a living actor |

**Pairs on one object.** The object record is the form handle, not the `Object`, since a form can have several (the native type and each attached script). It is deliberately wider
than the failing pairs: once a listed native ran on an object, any handed-over native on that object waits, listed or not, from any stack, which is close to what vanilla's object lock
did, and it avoids having to name pairs. The cost is that a loop of `AddSpell` or `EquipItem` calls on one actor runs at one per `Update`, as in vanilla, and other natives on that actor
or from that stack wait too. Other actors and stacks are unaffected.

The reason `RemoveSpell` then `AddSpell` breaks (found in the original code): `Actor.RemoveSpell` only queues the removal (`BSTaskPool::QueueRemoveSpell`) and returns true whatever
the outcome, while `Actor.AddSpell` applies the effects and updates the spell list at once. In one `Update` the add finds the spell still in the list, does not add it again, and the queued
removal then removes it, so the ability is gone. With a frame between them the removal lands first. Seen in Automatic Attribute Advancement (`ApplyStat`: `SetNthEffectMagnitude`,
`RemoveSpell`, `AddSpell`): the attribute abilities never applied and the character stats stayed at base.

`EffectShader.Play` and `VisualEffect.Play` then `Stop` break for the same reason (found in the original code): `Play` creates the effect and hands it to the task queue
(`TaskQueueInterface`, SE 38079, AE 39033), while `Stop` goes through the effects that are already playing (`ProcessLists::magicEffects`) at once and marks the matching ones as
finished. In one `Update` the stop finds nothing, and the effect then starts with nobody left to stop it. `MQKillDragonScript` does this with `DragonHolesMagicFXS`, which has no
time limit there, when a dragon's soul is absorbed.

Measured with a custom unit test script (one run each, 3 samples per cell; "back to back" means both natives in one `Update`):

| Pair | Engine before | Engine now | Vanilla |
|---|---|---|---|
| `RemoveSpell`, `AddSpell` | 0/3 | 3/3 | 3/3 |
| `RemovePerk`, `AddPerk` | 0/3 | 3/3 | 3/3 |
| `UnequipItem`, `EquipItem` | 0/3 | 3/3 | 3/3 |
| `UnequipItemSlot`, `EquipItem` | 0/3 | 3/3 | 3/3 |
| `EquipItem`, `UnequipItem` | 0/3 | 1/3 | 2/3 (flaky) |
| `EquipItem`, `UnequipAll` | 0/3 | 2/3 | 2/3 (flaky) |


**Limits:**
- A delayed call runs at least one `Update` later. It can run later: the sweep takes at most 25 stacks per `Update` and shares its list with other `kOther` parks. Later is acceptable for all three families.
- Most entries are Inferred, not confirmed. The list is cautious on purpose, so some of them slow scripts that would run fine.
- A re-entrant `Update` (one reached from inside a native, see [Update window](#update-window)) runs `MarkUpdateStart` again and clears the records of the outer `Update`.
  That matches vanilla, whose nested `Update` is also a full message loop pass. No crash: the sets are never iterated and are only touched outside the native's `Call`.
- Stacks are recorded by raw pointer. A stack that finishes and is replaced by a new one at the same address in the same `Update` delays the new stack's first handed-over native once.
- The sweep has to stay synchronous. A retry from another thread passes `a_callingFromTasklets` true, sees the open window, parks again and starves the call.
- `UnequipItemEx` then `EquipItemEx` was measured (vanilla 60/60, without the entry 0/60). `EquipItemById` has the same check for a worn item and is listed with them, not measured.
- Not measured, so not listed: the other ways to equip, and `PlayIdle` and `SetAnimationVariable*`. `DrawWeapon` and
  `SheatheWeapon` are listed as starters, but not measured as the response to an animation event.
- This is a workaround for scripts, not a fix of the natives. The long-term fix is to patch the natives (`RemoveSpell` and the others) so a pair behaves in one frame, then remove them from the lists.

### Natives never run on tasklet workers

Code: the `functionCallableFromTasklets` check in `AttemptFunctionCall` in
[`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp), the `DIVERGENCE` comment there.

**Vanilla:** a native registered as callable from tasklets (`CanBeCalledFromTasklets`, the "no wait" flag SKSE plugins set)
runs on a job thread. Script tasklets are one of several jobs the game runs in parallel during a specific portion of each
frame, and the main thread joins all of them before it continues. So the native can overlap with the other jobs of that phase,
but never with the main-thread work of the rest of the frame.

**Engine:** tasklet workers run continuously, not in that one portion of the frame, so such a native could overlap with the main
thread and with everything else the game does outside the job phase. Every native is therefore treated as not callable from
tasklets (`CanBeCalledFromTasklets() && !GetIsNative()`), and `AttemptFunctionCall` sends it down the non-tasklet path:

- Called from a worker while the [update window](#update-window) is open: handed to the update thread and run there.
- Called from a worker while it is closed: queued as a function message and run during the next `Update`.
- Called from the update thread: unchanged, it runs inline.

Script functions are not natives and keep running on workers. Auto-property accessors (`AutoPropGetFunction` /
`AutoPropSetFunction`, picked when `PropertyTypeInfo::autoVarIndex != -1`) also stay on workers. Their `GetIsNative` and
`CanBeCalledFromTasklets` both return true (`MOV AL,1; RET` in the game, AE IDs 105241/105252 and 105261/105272), but `Call`
only copies one variable of the object the stack has already locked. Without this exception, every auto-property read or
write from a worker was handed to the update thread, or queued for the next `Update` with the object lock held.
Besides those, the only exceptions are the natives listed in [`Tasklet/WorkerNatives.cpp`](Tasklet/WorkerNatives.cpp) ([below](#natives-on-workers)).

Any other native now only ever runs in a context vanilla already
used for natives that are not tasklet-callable (the update thread, in update mode), so a plugin native that is safe in
vanilla is not exposed to anything new. The tasklet-callable flag no longer lets a native run on a worker (except the ones listed below). It still decides
whether the [first native of a new stack](#first-native-of-a-new-stack) waits, and the compatibility helper never blocks a flagged native.

**Why:** NiOverride (RaceMenu/skee) was the canary. In a Skyrim VR run, `NiOverride.UpdateNodeTransform` ran on a worker, 39
seconds after the process started and while the update thread was running a burst of `Is3DLoaded` and `Actor.IsEquipped`
calls, and crashed in game code (a null pointer read in the node/skeleton update, reached through `skeevr.dll`). Moving only
NiOverride to the update thread stopped the crash in the next run (one run, not proof). Other plugin natives that touch
actors, 3D or menus (`UI.Invoke*`, the `Game` tint mask setters, `ColorForm.SetColor`, VRIK slot setters) could break the same
way, and a list only covers what has already been seen crashing, so the rule was widened to all natives as a catch-all.

**Performance (benchmark, one script, 60 FPS, vanilla measured; full table in
[`docs/baselines/2026-12-09-vanilla-vs-native-non-tasklet`](../../docs/baselines/2026-12-09-vanilla-vs-native-non-tasklet/RESULTS.md)):**

| Native calls per frame | Vanilla (measured) | Engine, all natives non-tasklet | Engine vs vanilla |
|---|---|---|---|
| Natives vanilla ran on tasklets (`Math.*`, `Game.GetForm`, `GetFormFromFile`, 4 calls/iter transcendental) | 30 (64 for the 4 calls/iter loop) | 392-812 | 13-25x |
| Natives vanilla ran as non-tasklet (`GetPlayer`, `GetItemCount`, `FindClosestActor`, ...) | 1.0 | 375-750 (`PlaceAtMe` 74, measured before it was added to the [compatibility helper](#compatibility-helper), now about 1 like vanilla) | 73-720x (about 360x for the typical light native) |

Vanilla gets one non-tasklet native call per script per frame, and its tasklet natives are limited by the script slice
(about 30 loop iterations of 7 instructions per frame, so two slices of about 100 instructions per frame). The engine's
throughput is set per frame (the update window's share of the `Update` budget), so calls per second scale with the frame rate:
about 33k/s at 60 FPS and 132k/s at 240 FPS. Before this change the engine ran tasklet natives at about 1.4M/s, so the
change costs those natives about 30x at 60 FPS and about 7-8x at 240 FPS, and they remain well ahead of vanilla. Script-only
work does not depend on this change.

- Most real-world scripts spend their native calls on gameplay natives (`Game.GetPlayer`, `GetItemCount`, `Is3DLoaded`, ...)
  that were already non-tasklet in vanilla, and gain hundreds of times the vanilla rate.
- Scripts that loop over natives that vanilla ran on tasklets (`Math.*`, `Game.GetFormFromFile`) lose the most compared to the
  previous build, but still run at 13-25x the vanilla per-frame rate (vanilla's rate is per frame and assumed not to change
  with frame rate; it was measured at 60 FPS only).
- The calls of all scripts share the per-frame total, they do not each get it.

**Limits:**
- A trusted allowlist of natives that stay on tasklets (`Math.*`, `Game.GetForm*`, `Utility.Random*`) would restore their speed.
  `WorkerNatives` only lists what a bug needed so far.
- Cheap natives now cost an update thread hop and a share of the frame's update budget, even when they would be safe on a worker.

#### Natives on workers

Code: [`Tasklet/WorkerNatives.cpp`](Tasklet/WorkerNatives.cpp), `AttemptFunctionCall`, `CompatibilityHelper::NoteWorkerCall`.

This list is a band-aid, like the [compatibility helper](#compatibility-helper). It should go away once these natives have a proper fix, or can opt in to tasklets
themselves.

A listed native has to be registered as callable from tasklets, and has to be safe in the engine's tasklets too. The worker then calls it inline. Two rules:
- It can run at any time, next to the game logic, and on several threads at once.
- It does not defer logic that a game reader could see too early, unless vanilla allows the same.

| Natives | Why they are listed | Why they are safe |
|---|---|---|
| `ModEvent.*` (SKSE) | A script creates an event, pushes its arguments and sends it in one go. With every call handed to the update thread, the stack waits several times while SKSE stores the unsent event under its stack ID. On a save SKSE looks that stack up and follows a pointer that is not one, and the game crashes ([#29](https://github.com/Nightfallstorm/OpenPapyrus/issues/29), the bug itself is in SKSE) | They work on SKSE's object storage, which has its own lock. `Send` walks SKSE's registrations under their lock and queues an event on the VM, which takes no lock that `Update` holds while it runs natives |
| `UICallback.*` (SKSE) | Same pattern, same storage and same crash on a save as `ModEvent` (read in the SKSE source, not reproduced) | `Create`, `Push*` and `Release` only touch the stored command. `Send` moves it to SKSE's UI queue, which has its own lock |
| `SpawnerTask.Create`, `AddSpawn`, `Cancel` (SKSE) | Same storage and same crash on a save (read in the SKSE source, not reproduced). `Run` is latent and not callable from tasklets, so a stack still holds the task while it waits for `Run`, as in vanilla | They only fill the stored task. `AddSpawn` also asks the game for the target's reference handle (AE 16212, SE 15967), which creates a missing one under the handle manager's lock |

`ModEvent.Send` and `UICallback.Send` are also on the [compatibility helper](#compatibility-helper)'s list. `NoteWorkerCall` records them from the worker, so the stack's next game native still waits for the
next `Update`.

A stack can still hold an event during a save when the script itself waits in between (an argument that comes from a game native, a `Utility.Wait`), as in vanilla.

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

Code: `ValidateSignatureAndFixupNones` in [`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp), helpers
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

Code: `DispatchStaticCall` and `AttemptFunctionCall` in [`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp).

**Vanilla:** two lookups are used without checking them, and crash the game when they find nothing:
- `DispatchStaticCall` (how the game and plugins call a global function) calls the function it looked up, even when the class has no
  such function. A class that failed to link behaves the same on every call after the first.
- The error messages of `AttemptFunctionCall` print the name of the object's type, even when the type is missing. That is the case
  for a parent call from a script without a parent.

**Engine:** `DispatchStaticCall` logs "Static function X not found on object Y, call ignored." and returns false. The error messages
print `<unknown object>` for a missing type, and the call returns `None` like any other failed call.

### Stack ID 0 reserved

Code: `CreateStack` in [`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp).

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

Code: `AttemptStackThaw` in [`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp).

**Vanilla:** a frozen stack must take its object's lock again before it runs. When another stack holds that lock, the function still
reports success, so `ProcessResumeQueue` removes the stack from the frozen list without resuming it, and the script never runs again.
Stacks that do thaw keep `freezeState` at `kFrozen`.

**Engine:**
- A stack that cannot take the lock stays in the frozen list and is retried on the next `Update`. Object locks are not restored by a
  load and the workers start running thawed stacks while the rest are still being thawed, so this is easier to hit here than in vanilla.
- A thawed stack is set back to `kUnfrozen`. Vanilla only ever checks for `kFreezing`, but the
  [final return on a worker](#tasklet-decoupling) and `PapyrusVM.ShallowClone` check for a frozen stack too.

### VR playroom parking

**VR builds only** (`ENABLE_SKYRIM_VR`). Code: `VR::IsPlayroomActive` / `ResetPlayroomEntered` in [`VRPlayroom.cpp`](VRPlayroom.cpp),
the gate at the top of `AttemptFunctionCall` and the stack count in `ProcessResumeQueue` in
[`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp), and `kWaitingPlayroomVR` / `waitingPlayroomVRStacks` in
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
[`VirtualMachine.cpp`](BSScript/Internal/VirtualMachine.cpp).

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
