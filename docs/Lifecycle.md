# Native lifecycle interface - ABI 2

[OpenPapyrusAPI.h](../include/OpenPapyrusAPI.h) is a standalone Windows x64 C header. ABI 1 continues to expose the [profiling queues](Profiling.md). ABI 2 adds synchronous read-only observers. No events in this interface are routed through a profiling queue.

## Discovery

Resolve GetOpenPapyrusAPI on the loaded provider and request OP_ABI_V2. Validate the ABI, table size up to the last member you use, capability bits, function pointers and ownership of the actual primary IVirtualMachine. The base table starts at offset zero. If version 2 is absent, request version 1 for profiling only. Absence of version 2 does not identify the active VM.

~~~cpp
const OP_API* p = get(OP_ABI_V2);
if (!p || p->abi != OP_ABI_V2 ||
    p->size < offsetof(OP_API_V2, generation) + sizeof(void*) ||
    !(p->capabilities & OP_CAP_PROCESS) || !p->owns_vm || !p->owns_vm(vm)) {
    return;
}
auto api = reinterpret_cast<const OP_API_V2*>(p);
if (!api->listen || !api->retire) {
    return;
}
OP_Listener listener{sizeof(OP_Listener), OP_PROCESS, context, begin, end};
auto token = api->listen(&listener);
~~~

Use operation bits in operations and OP_CAP_* bits in capabilities. These are different masks. The provider copies the listener descriptor. Zero means invalid input or all 32 slots are occupied. Only terminal-only subscribers may omit begin. Hold the context and callback code alive until retire returns OP_DRAINED.

## Pairing and concurrency

A boundary pins the eligible listeners before the first callback. Each successful begin returns a 64-bit cookie, including zero. End receives it exactly once on that thread, including during normal C++ unwinding. Listeners begin in slot order and end in reverse order. Do not depend on ordering between plugins. Calls on different threads may overlap, including successive slices of one stack. Match work_id and cookie, not a global current operation. Callbacks must not throw. A throwing begin is treated as a broken subscriber, without a fabricated matching cookie.

Retire is nonblocking. OP_BUSY removes the listener from future snapshots but some callbacks may still start or finish. Retry from outside callbacks until OP_DRAINED. OP_UNKNOWN means the token is not registered. Do not spin waiting inside callbacks or unload while a lease is live. Thread shutdown, process crashes, memory exhaustion and forced termination cannot provide delivery guarantees.

Callbacks never run with the subscription registry locked. Execution may already be inside a VM transaction, a native call or other caller-owned critical section. Keep handlers short. Never block on VM progress, call Papyrus, re-enter the VM, or acquire a lock needed by the current operation. Copy scalar metadata immediately. The arguments of begin, including self, frame and strings, are borrowed for that callback only. Object and frame are opaque pointers to the current BSScript object and frame when present. Acquiring a separate owning reference to an object requires the appropriate engine ABI. Do not retain a frame or treat stack_identity as a pointer.

## Operations

| Capability | Operation | Semantics |
|---|---|---|
| OP_CAP_PROCESS | OP_PROCESS | One pair per entered CodeTasklet::Process. After pinning tasklet and stack, begin samples the top receiver before frame setup. End uses the copied boundary only. There is no pair for work discarded before execution. A slice can end after a nested stack terminal. |
| OP_CAP_TERMINAL | OP_TERMINAL | End only, cookie zero. Before registered removal, snapshot stack identity, ID, depth, finished state and emptiness. Delivery follows erase or reset clear, outside the provider's running-stack guard. A nested removal waits for its outermost instrumented scope on the same thread, potentially until the end of Update. |
| OP_CAP_NATIVE_OBSERVER | OP_NATIVE_CALL | Wraps native IFunction::Call in the normal and update-window dispatch paths. Begin exposes the native frame, function and script. End carries the original numeric CallResult. Retry and abort report OP_FAILED. An in-progress return may complete later. No interception or argument mutation. |
| OP_CAP_VM_LIFECYCLE | OP_SAVE, OP_LOAD, OP_DROP | VM save/load interface boundaries under the tasklet execution guard. Save and load result is the returned bool. Interpret load output flags only with OP_LOAD_FLAGS_VALID. Drop invalidates the previous generation. These boundaries do not describe the entire game's load operation. |

OP_OK and OP_EXCEPTION describe the execution boundary. Neither proves a script reached its intended effect. OP_REMOVED requires both OP_STACK_FINISHED and OP_STACK_EMPTY at ordinary removal. OP_DISCARDED covers other ordinary removals. OP_INVALIDATED is a reset snapshot, even for an empty stack. These states do not distinguish all Papyrus-level failures or prove assignment to a caller. End result is -1 where no numeric result exists.

## Stack tickets

Check OP_CAP_STACK_TICKET and the size through stack_ticket. Maintain an uninterrupted OP_TERMINAL subscription. For a live, retained Stack, call stack_ticket(vm, stack, id, &out) without consumer locks. Do not call it as part of a boundary callback. The resolver takes the running-stack lock, compares both the ID and the exact registered object and only then acquires the registry lock. Success returns 1. A failed lookup leaves no usable result.

The key is the VM instance plus generation, lifetime and stack_id. Tokens are local to the current process and observation session. A later stack can occupy the same memory and reuse the same ID. Acquire an independent reference before lookup. The stack can finish immediately after lookup, before the consumer publishes the ticket. Retain concurrent terminal records and reconcile them before publishing an active binding. Clear bindings after subscription gaps. Generation advances when the engine drops its running data. A terminal contains the original ticket and the generation observed at delivery. No global ordering between threads or with a nested load is promised.

## Verification

Copy the linked tests directory into the checkout before running the offline harness.

Run [tests/profile/run.cmd](https://github.com/KonstantinLebedkov/OpenPapyrus/tree/93db726e7709179d410feb51e31c54f94d56f32f/tests) in an x64 developer shell from a writable scratch directory. It checks both ABI layouts, a C client DLL lookup, the lifecycle provider with a synthetic resolver, and stress cases. In Skyrim, separately verify completion, cancellation, nested latent returns, resets, loading a saved stack and rejected saves. Compare stack lifetimes rather than raw IDs. Check the worker and update-thread routes and measure contention under realistic script load. ABI 2 is observation only. See [ABI 3](Control.md) for opt-in call control.
