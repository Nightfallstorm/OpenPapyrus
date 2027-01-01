# Hooks

This folder contains the hooks that connect the re-created Papyrus engine to Skyrim.

## Engine swap-out

`VirtualMachineCtorHook` is the hook that performs the engine swap. It intercepts the creation of the original
`VirtualMachine` inside the `SkyrimVM` constructor and instead constructs our own `VirtualMachine`, handing it the same
dependencies Skyrim would have given the original (error logger, memory page policy, handle policy, bind policy, etc.).
The new instance is returned to `SkyrimVM` as its `IVirtualMachine`, along with the save/load and debug interfaces it
provides.

Which implementation is installed is chosen at compile time with `USE_REFERENCE_VM` in [`hooks.h`](hooks.h):

- `false` (default): the improved [`engine`](../engine) `VirtualMachine` (`Engine::BSScript::Internal::VirtualMachine`)
- `true`: the historical [`reference`](../reference) `VirtualMachine` (`Source::BSScript::Internal::VirtualMachine`), a
  frozen re-creation of vanilla that is not maintained alongside `engine`. Useful for rough comparison against vanilla behavior

## Delayed-call pools

`SkyrimVMCtorHook` intercepts the call that constructs `SkyrimVM` and, once the original constructor has returned, replaces
the four `DelayFunctor` queues in its runtime data (`renderSafeFunctorQueue1/2`, `postRenderFunctorQueue1/2`). Both places
the game constructs `SkyrimVM` are hooked, so every construction goes through it.

**Vanilla:** each queue is a linked list whose nodes come from its own `BSTStaticFreeList<..., 512>` embedded in `SkyrimVM`.
When a pool is full the push fails and nothing queues the call again. This affects everything that queues a `DelayFunctor`
(`MoveTo`, `SetPosition`, `SetMotionType`, `DropObject`, `AttachAshPile`, `SendPlayerToJail`, `RemoveItem`, and plugin
functors). A latent call such as `RemoveItem` then logs "Latent function RemoveItem did not successfully start - aborting
call". This was observed in a test run of sorting 6,000 items in LOTD's sort chest, using PapyrusVM
parallelization to push all `RemoveItem` calls in a short amount of frames. This test greatly overwhelmed the `512` queue limit and
caused several items to fail to move

**Engine:** each queue is re-constructed in place with its `freeList` pointing at a static pool of 16,384 entries (0x4000)
that lives in this DLL. The `SkyrimVM` layout is the game's, so the queues are reached through
`SkyrimVM::GetRuntimeData2()`, which handles the version shifts. The pools are meant to be reused if `SkyrimVM` is recreated, because
the queue destructor returns every node to the pool before it dies (not exercised in a run yet).

**Limits:**
- The pools are still fixed-size. A queue with more than 16,384 pending functors still refuses new ones, exactly like vanilla at
  512. A dynamic pool appears to be much more complex/fragile and not worth it at this time. At 32x the size, even the heaviest bursty workloads
  should fit within the pools
- Memory: 256 KiB per pool, 1 MiB for all four, committed at startup. Each pending functor is also a heap object of about 0x30
  bytes (`RemoveItemFunctor`), so a completely full pool is roughly four to five times that.
- The new queues carry the vtable CLIB compiles, so their push, pop and lock code is CLIB's (an atomic compare-exchange
  spin lock with `_mm_pause`), not the game's original code.
- The throughput is unchanged: the game still runs these functors within its 5% papyrus budget per frame, so a big burst now waits in
  the queue instead of failing. Functors that ask to be requeued still allocate from the write queue's pool each frame.
- The old 512-entry pools stay in `SkyrimVM` unused.

## Latent calls

Code: `SetWaitingOnLatentHook` in [`hooks.h`](hooks.h) and [`hooks.cpp`](hooks.cpp). Not installed when `USE_REFERENCE_VM` is set (the reference VM keeps the game's own function).

**Vanilla:** a latent native (the game's `RemoveItem`, `MoveTo`, `Utility.Wait`, or a plugin's) tells the VM that the calling stack now waits for the native to finish by calling
`VirtualMachine::SetWaitingForLatent(stackID)`. The game and plugins call that function directly, by address. It is a plain member function, not one of the `IVirtualMachine` virtuals, so
swapping the VM object does not redirect it.

**Engine:** the whole function is replaced, and the call goes to `OpenVM::SetWaitingForLatent` (which parks the stack in `waitingLatentReturns`, as the original does for the original VM's fields). The
thunk takes the VM pointer the game passes, and ignores it: the only VM is the singleton.

**Limits:**
- The thunk can run on any thread that starts a latent native, including while that thread holds its own locks. `SetWaitingForLatent` only takes `runningStacksLock`.
- The VM singleton must exist when a latent native runs (it is created with the game's VM), and the thunk does not check.

## VR hooks

`ReturnToMainMenuHook` wraps the call the game makes when it returns to the main menu and
resets the VR Playroom's "has been entered" state first, so the playroom parking starts again for the next session. See
[VR playroom parking](../engine/README.md#vr-playroom-parking). It is always compiled (one DLL serves SE, AE and VR), and
`Install()` returns immediately unless `REL::Module::IsVR()`, so it does nothing on SE and AE.

## Future hooks

Not all of Papyrus lives inside the virtual machine. Other parts of the Papyrus logic that sit outside it may need their own
hooks in the future, and they will be added here alongside the engine swap.
