# Stack inspection and latent completion (0.3.3)

GetOpenPapyrusAPI(3) retains the 168-byte prefix. Check the capability, table size through the individual field and non-null entry. visit_stacks ends at byte 176 and return_latent at byte 184 on x64. Verify owns_vm and retain an OP_TERMINAL subscription for the entire use of tickets. Do not retire the subscription concurrently with these operations.

## OP_CAP_STACK_VIEWS

visit_stacks(vm, tickets, count, visit, context) takes distinct current OP_Ticket values. Resolve them through with_stack or stack_ticket. One invalid member rejects the entire set. A successful visit receives every row in request order. The pair (NULL, 0) instead enumerates every current waitingLatentReturns entry, in unspecified order, including one callback with zero rows for an empty set. This mode requires no cosave. Do not infer ownership from an ID alone.

Compare the result with OP_ACCESS_OK (1). OP_ACCESS_BUSY (2) requests a later attempt outside locks. OP_ACCESS_INVALID (0) indicates an unavailable contract, invalid input, stale ticket or inconsistent stack. Neither failure invokes the visitor. Submit from outside VM execution, or synchronously in the checkpoint selector below. A native, Process or Update callback cannot inspect an executing VM. Continuous workload can delay admission. No retry loop inside a callback.

The operation excludes instrumented Process, Update, reload, save/load, drop and external latent transitions while reading. It tries the freeze and running locks. A visit can delay new execution until it returns. Keep the callback short, nonthrowing and read-only. Take no locks, never reenter the VM, and never wait for another thread. Read top, previousFrame, owningFunction, IP, self and frame slots only during the callback. Use matching SDK layouts. Retain needed references in prepared storage and perform releases after the visit. Object references may invoke handle policy on refcount transitions. Avoid operations that could reenter the VM. Resolve handles outside the visit. No guarantee covers mutable object or array contents, external memory writes or unauthorized calls into VM internals.

Each row contains the current ticket in wait.ticket even for a nonwaiting stack, in which case wait.serial is zero. The two freeze fields and state are the SDK enum values at observation. Keep no borrowed frame or local pointers. A snapshot grants no future access. Reconcile OP_TERMINAL with any subsequent publication.

## OP_CAP_LATENT_RETURN

Use return_latent(vm, &wait, &value) only for an operation you own, from an ordinary VM-compatible return context outside VM callbacks and locks. Supply an independent BSScript::Variable matching the exact native return type, including a default None variable for void. Do not mix with raw ReturnFromLatent for the same operation. The numeric identities are opaque. Copy OP_Wait unchanged. Never serialize or reuse it after load.

The provider checks the generation, lifetime, ID, waiting role, top frame, function, wait serial and result type under the running lock. It keeps that lock through ordinary removal. OK means the wait was consumed, independent of subsequent script execution. Never retry after OK. BUSY includes freeze or concurrent execution. INVALID requires reconciliation, never an unchecked fallback. A later wait even in the same stack at the same address needs its own token.

## OP_CAP_VM_CHECKPOINTS

Use control with OP_SAVE_READY or OP_LOAD_READY. Selectors receive site.vm and site.ticket.generation under TaskletExecutionGuard. Use visit_stacks synchronously. Stage the whole set, validate roles and publish together on success. Return OP_PASS. No settlement follows a pass. OP_SAVE_READY runs after PrepareForSave and before the original VM serializer. OP_DENY_SAVE here or at the earlier OP_SAVE_CHECK returns false from VM SaveGame and settles the denying controller with OP_COMMIT. Earlier denial prevents later dispatch. OP_LOAD_READY is observational, only after successful original LoadGame with valid outputs, load OK and no invalid-save flag, before OP_LOAD ends and the tasklet hold is released. Other selector results are ignored at these two new points.

For early exclusion see [save admission](SaveAdmission.md). On Skyrim 1.7.104 a VM refusal can skip cosave serialization while the ESS writer continues. OP_LOAD_READY precedes SKSE cosave loading on the ordinary load path.

The snapshot covers the visitor only. Other callers can change the world after it returns. A VM checkpoint provides neither a file transaction nor a veto of a complete game save. SKSE cosave data can be absent, late or invalid. Do not assume a particular order, restore a subset on a failed match, or treat a VM refusal as rollback of ESS or SKSE. No callback suspends the engine awaiting an external consumer.
