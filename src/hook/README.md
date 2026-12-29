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
- `true`: the faithful [`reference`](../reference) `VirtualMachine` (`Source::BSScript::Internal::VirtualMachine`), useful for
  comparing against vanilla behavior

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

## Saved strings

`ReadableStringTableInitHook` replaces `ReadableStringTable::Init`, the function that reads the string table of a save or a compiled
script, with the engine's version. It jumps from the start of the function, so all places that call it are covered. The function
belongs to `LoadGame` and the script loader, which are still the original code, so the engine swap does not reach it. It is only
installed with the improved engine (`USE_REFERENCE_VM` set to `false`). See [Long saved strings](../engine/README.md#long-saved-strings).

## VR hooks

`ReturnToMainMenuHook` (VR builds only, `ENABLE_SKYRIM_VR`) wraps the call the game makes when it returns to the main menu and
resets the VR Playroom's "has been entered" state first, so the playroom parking starts again for the next session. See
[VR playroom parking](../engine/README.md#vr-playroom-parking).

## Future hooks

Not all of Papyrus lives inside the virtual machine. Other parts of the Papyrus logic that sit outside it may need their own
hooks in the future, and they will be added here alongside the engine swap.
