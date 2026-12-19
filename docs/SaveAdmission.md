# Early save admission (0.3.4)

The optional OP_CAP_SAVE_ADMISSION extension coordinates temporary, non-serializable changes with BGSSaveLoadManager::Save_Impl. The adapter checks the resolved entry on non-VR SE and AE at load time. Other VM functionality remains usable when this adapter is unavailable.

## Discovery and ownership

Query GetOpenPapyrusAPI(3) after SKSE plugin initialization. Early queries may have returned an immutable table without the extension. Check the ABI, size through end_change (200 bytes on x64), capability, both pointers, owns_vm and generation. The earlier 184-byte prefix is unchanged. A cached pointer cannot indicate a later change in hook coverage. begin_change validates coverage again.

1. Before the first unsafe side effect, call begin_change(vm, generation, &token) with a fresh output variable. Only OP_ACCESS_OK (1) grants permission. BUSY (2) means defer without effects and retry later. INVALID (0) requires reconciliation. Never treat the result as boolean.
2. Hold the opaque token until the state is safe to save or its discard has been confirmed. Keep it across continuations if necessary. No thread affinity is required. Independently revalidate the world and any retained game data when resuming.
3. Release the token once with the same provider's end_change(token), including after a confirmed world reset. The return is OP_ACCESS_OK or OP_ACCESS_INVALID. An old release cannot retire a later reservation. Do not serialize tokens or release someone else's token. No timeout or implicit retirement occurs. Leaked tokens prevent saves for the remaining process lifetime.

The provider can hold 64 simultaneous changes. Changes can overlap one another. A save excludes every change. No mutex is held across the original function. Both sides use single-attempt atomics. Contention can produce BUSY even before capacity is reached.

## Game behavior

The adapter uses Address Library IDs 34818 (SE) and 35727 (AE). At SKSE initialization it checks the instruction boundary and continuation at the resolved entry, reserves a nearby SKSE trampoline, moves the single home-slot store and resumes at the next instruction. It checks the branch, continuation and relay before publishing the capability. It also checks at PostPostLoad, on discovery and at admission. A conflicting entry is left alone. Do not assume protection against subsequent third-party rewrites, direct calls to lower serializers or operations already in flight.

When a change or another save is active, the hook returns false without calling Save_Impl and queues a HUD notification. No automatic retry is made. Some callers ignore the boolean. On admission the original receives all four arguments exactly once. Its result is forwarded and admission is released on normal return or unwind. Manager return does not acknowledge disk durability. This API cannot undo an earlier write, recover a file pair after a crash or cancel a load. Never use OP_DENY_SAVE as a substitute.

## Verification

Copy the linked tests directory into the checkout before running the offline harness.

Run [tests/profile/run.cmd](https://github.com/KonstantinLebedkov/OpenPapyrus/tree/93db726e7709179d410feb51e31c54f94d56f32f/tests) from a writable directory in an x64 MSVC tools shell. AdmissionTests exercises the actual entry adapter on a local MASM fixture. TestProvider.dll deliberately has no manager hook and must report no admission capability.

For game validation use a separate new game and test both with and without the cosave accelerator. Confirm the hook log and capability after plugin initialization. While holding a token, check new saves, explicit overwrite, quicksave, autosave and console requests for file creation, deletion, rename and delayed writes to ESS, cosave and backups. Release the last token, save again and load the pair. Check busy admission during a manager call, repeated attempts, world changes, other plugins and loss of coverage.
