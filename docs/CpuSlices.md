# CPU profiling intervals in Native API 0.3.8

Use OP_PROFILE_ENTRY to count invocations. Use OP_CPU_SLICE to measure execution on the current thread. A single invocation can span multiple intervals and threads. The provider reports boundaries and leaves the clock choice to the client.

## Discovery

Query ABI 3 and check the returned size before accessing the appended field. The prefix through can_replay_void is unchanged.

```cpp
const auto* api = reinterpret_cast<const OP_API_V3*>(GetOpenPapyrusAPI(3));
if (api && api->v2.base.size >= offsetof(OP_API_V3, capabilities2) + sizeof(uint64_t)
        && (api->capabilities2 & OP_CAP2_CPU_SLICE)) {
    // Subscribe through api->v2.listen with OP_CPU_SLICE in operations.
}
```

## Measurement

- Each successful begin has a matching end on the same thread with the same work_id, thread_id and cookie. OP_CPU_NATIVE in boundary.flags marks native execution. For a normally returned native call, end.result contains the original CallResult.
- Read OP_Begin directly. Frame, previousFrame, owningFunction and names are borrowed during begin only. Copy the identity you need immediately. The ticket supplies generation and stack ID with lifetime zero. Never pass it to stack access operations.
- Bytecode intervals stop before call dispatch, return processing, freezing or rescheduling. Execution in a callee or resumed caller starts another interval. A native interval surrounds IFunction::Call on the executing thread, including the update thread for handed-off calls. No per-opcode events are generated.
- Dispatch queues, suspension and latent waits between intervals are excluded. Work internal to a native call remains inside its interval. For synchronous reentry, subtract nested intervals on that thread when computing exclusive costs. Avoid attributing a resumed interval as another invocation.
- Sample a thread CPU counter at the end of begin and the start of end. Short intervals may fall below the clock resolution. Cycle counts include some instrumentation overhead. Neither measure represents elapsed time from enqueue to completion.
- Avoid calls into the VM from callbacks. Follow [listener retirement](Lifecycle.md) and keep callback code and storage alive until OP_DRAINED. Normal entry profiling remains available independently.
