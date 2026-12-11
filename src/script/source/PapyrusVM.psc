Scriptname PapyrusVM
{ Advanced set of functions for manipulating the Papyrus VM, individual stack events, and other advanced internal logic }

; Use these functions with caution! These APIs are very powerful. See the OpenPapyrus Wiki for the best way to use this logic
; https://github.com/Nightfallstorm/OpenPapyrus/wiki/Papyrus-API


; --------------------------------------------------- Information ---------------------------------------------------- ;

; Returns current papyrus VM version. Use this to check if the mod is installed. Current API is 1
; All future additions will be marked by the API required to access it
; Available since API: 1
int Function GetPapyrusVMVersion() global native

; Acquires the Stack ID of the caller. Papyrus treats this as a signed int, so negative IDs are possible/valid
; Available since API: 1
int Function MyStackID() global native

; --------------------------------------------------- Multi-Threading ------------------------------------------------ ;

; Spawns a shallow clone of the caller. This clone stack event starts at exactly where the original caller is positioned
; in its current function logic. After that function has finished for the clone, it dies
; Returns -1 on failure. On success, the clone receives "0", and the parent receives the clone's stack ID
; In general, the clone event will return first
; Available since API: 1
int Function ShallowClone() global native


; Want to add VM functionality, like async awaiting a stack, spawn stack events from specific script call, terminate an in-progress event,
; or something else that is cool? Consider making a request for it, or even better, PR it :)


