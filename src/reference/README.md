<!--TODO: Populate readme-->

This folder contains the WIP reversed Papyrus, with stubs as necessary while the reversing is populated

SE (1.5.97) reversing only, at least for now

End goal:
- Drop-in replacement of `SkyrimVM->impl` with `Source::BSScript::Internal::VirtualMachine` instance
- Source instance is recreation of reversed `VirtualMachine`. All logic is recreated within CLIB and/or this `reference` folder
- For all logic, this includes all classes used by `VirtualMachine` (eg: `Stack`, `CodeTasklet`, etc.).
  - No calls back into Skyrim.exe will be made, allowing complete source code understanding of the engine

Exceptions to source-recreation (where we will call back into Skyrim):
- MemoryManager -- Possible to have entire Engine outside Skyrim's manager using our own memory management, but well outside scope 
- BSTList/StaticList/etc creation -- CLIB-NG already implements the relevant front-facing logic for understanding. VFunc implementation is out of scope