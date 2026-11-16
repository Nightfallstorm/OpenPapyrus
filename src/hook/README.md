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

## Future hooks

Not all of Papyrus lives inside the virtual machine. Other parts of the Papyrus logic that sit outside it may need their own
hooks in the future, and they will be added here alongside the engine swap.

## Debugging hooks

`ErrorLoggerHook` forwards Papyrus' internal error logger output into our own logs. It is temporary and intended only for debugging.
