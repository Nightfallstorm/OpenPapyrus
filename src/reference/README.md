# Reference engine

This folder (`Source` namespace) is a historical record of how Skyrim's script engine works in vanilla, re-created from
Skyrim SE (1.5.97). The engine in [`../engine`](../engine) started as a copy of it.

SE (1.5.97) reversing only, at least for now.

The logic was written to behave like the vanilla game. It differs from the original binary only for readability:
clear names, structured control flow, helper functions, RAII guards in place of manual lock/flag handling, and so on.

**This folder is frozen.** `engine` diverges freely and changes there are not copied here, so the two are no longer kept in
sync. Treat this as a reference for understanding vanilla, not as a maintained second engine. Outside of changes for
readability/documentation, or genuine mistakes not in the vanilla engine, no changes are to be made here
