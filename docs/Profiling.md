# Native profiling API, ABI 1

This proposal supports read-only tracing from independent SKSE plugins on Windows x64. It does not change Papyrus scripts or the PapyrusVM API level. The header [OpenPapyrusAPI.h](../include/OpenPapyrusAPI.h) uses C types and has no CommonLib dependency.

## Discovery

Obtain the already loaded plugin module after SKSE plugin loading. Resolve GetOpenPapyrusAPI by name as OP_GetAPI. Pass OP_ABI_V1. A missing export or a null table means this API is unavailable. [ABI 2](Lifecycle.md) adds separate synchronous listeners. Check the returned ABI, size and capability bits before using operations. Do not load a second VM. The interface lives in the provider until process shutdown. Compare the actual primary IVirtualMachine pointer received from SKSE via owns_vm once the VM exists. A false result does not identify some other VM. The reference implementation does not publish an owner.

The table and event layouts for ABI 1 are fixed. Future incompatible formats require a new ABI. Keep the default x64 calling convention and 8-byte packing. No consumer passes ownership of memory across modules.

## Example

~~~cpp
auto get = reinterpret_cast<OP_GetAPI>(GetProcAddress(module, "GetOpenPapyrusAPI"));
const auto* api = get ? get(OP_ABI_V1) : nullptr;
if (!api || api->abi != OP_ABI_V1 || api->size < sizeof(OP_API) ||
    !(api->capabilities & OP_CAP_PROFILE) || !api->owns_vm(vm)) {
    return;
}
OP_Filter f{ OP_ALL, 4096, nullptr, nullptr };
auto token = api->subscribe(&f);
if (!token) {
    return;
}
// Store token and api. Drain regularly on a consumer-owned thread.
OP_Event batch[32];
uint64_t lost = 0;
auto n = api->read(token, batch, 32, &lost);
if (n != UINT32_MAX) {
    for (uint32_t i = 0; i < n; ++i) {
        observe(batch[i]);
    }
}
// Once the session ends, stop the reader and discard remaining records.
api->unsubscribe(token);
~~~

Up to 32 independent subscriptions accept 1 to 65536 records each. A zero token means invalid parameters, allocation failure or exhausted slots. The provider copies optional NUL-terminated script and function filters (at most 127 bytes, case-insensitive exact matching, null or empty selects all). Use OP_CAP_FILTERS to check support. Kinds is a nonempty bit mask. No VM pointers are stored in queue entries.

Read returns the number copied, zero for an empty queue, or UINT32_MAX for a stale token or invalid buffer. A zero capacity permits a null buffer. The optional lost counter is cumulative per subscription. A full ring discards incoming records and retains unread records. Internal tracking allocation failure is also reported as loss. Check lost before trusting a trace. Gaps in global sequence numbers can also reflect filtering. Unsubscribe returns one once and serializes with readers and writers. Clients process copies after read returns. The profiling queue never invokes a listener. This lossy channel cannot drive gameplay, veto a call or guarantee delivery.

## Semantics

- OP_ATTEMPT means the VM obtained a call query, before validation. It carries requested names, proposed depth and call_id zero. Invalid queries without names are excluded. Retries and requeues can repeat attempts. No attempt-to-entry bijection is implied.
- OP_ENTER occurs immediately before IFunction::Call, on the executing thread, including calls served by the update window. Names describe the resolved function. A pushed frame handed back without calling it produces no entry. The thread that executes a script body later can differ.
- OP_RETURN closes the observed frame before pop. OP_NORMAL indicates VM completion, including a None result. It makes no claim about a caller assignment or game-side effects. OP_ABORT and OP_RETRY close failed dispatches. Retrying creates a new ID. OP_RESET closes tracked frames at VM data reset.
- With OP_CAP_STACK_WAITS, OP_SUSPEND and OP_RESUME cover explicit latent waits and suspension-manager waits of tracked top frames. They exclude ordinary scheduling gaps and time spent waiting on an update-thread handoff. They are not CPU-time measurements.
- The generation advances at VM data reset. Call IDs are process-local. Parent ID zero means root or unobserved parent. A restored frame or a call already running at first subscription may have no tracking record. A later subscriber may see only the end of a call. Correlate by call ID, not by stack ID alone.
- Time is steady-clock nanoseconds at publication. Thread IDs are Win32 IDs. Records contain copied byte strings terminated at 127 bytes. OP_TRUNCATED marks shortening, which can split a multibyte character. OP_NATIVE applies to resolved frames.

The disabled path checks atomic interest bits. With listeners, producers serialize snapshots under a shared mutex, track active frames and copy matching events to bounded queues. Keep reads short. Benchmark contention in game before release.

## Verification

Copy the linked tests directory into the checkout before running the offline harness.

In a VS x64 developer prompt, run [tests/profile/run.cmd](https://github.com/KonstantinLebedkov/OpenPapyrus/tree/93db726e7709179d410feb51e31c54f94d56f32f/tests) from an empty scratch directory. It builds the producer tests and a C client against a minimal DLL. Do not load the full SKSE plugin outside Skyrim as a substitute for an in-game test. In game, verify a nested script, a native call served by the update window, a latent wait, a rejected call and a load boundary. Compare counts with script-side markers. Repeat with two clients, one saturated and one draining. Verify that disabling tracing leaves gameplay and save/load unchanged.
