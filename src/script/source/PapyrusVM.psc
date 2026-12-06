Scriptname PapyrusVM
{ Advanced set of functions for manipulating the Papyrus VM, individual stack events, and other advanced internal logic }

; TODO: Use these functions with caution! These APIs are very powerful. See the PapyrusNative Wiki for the best way to use this logic

; All functions here are marked "fast" where possible, so they do not wait an entire frame to execute


;Returns current papyrus VM version. Use this to check if the mod is installed. Current API is 1
;All future additions will be marked by the API required to access it
; "Fast" function
; Available since API: 1
int Function GetPapyrusVMVersion() global native

; Acquires the Stack ID of the caller. Papyrus treats this as a signed int, so negative IDs are possible/valid
; TODO: Validate this can't change
; "Fast" function
; Available since API: 1
int Function MyStackID() global native

; Spawns a shallow clone of the caller. This clone stack event starts at exactly where the original caller is positioned
; in its current function logic. After that function has finished for the clone, it dies
; Returns -1 on failure. On success, the clone receives "0", and the parent receives the clone's stack ID
; In general, the clone event will return first
; "Fast" function
; Available since API: 1
int Function ShallowClone() global native


; TODO: Way to "await" a stack event? Requires saving/loading handling





















; Deprecated, use IsNativeCallSpeedUpActive() instead
bool Function IsMainThreadTweakActive() global
    return IsNativeCallSpeedUpActive()
endFunction

bool Function IsNativeCallSpeedUpActive() global native

; Disables Native Call Speed Up for just the current event that calls this function. 
; This will only disable the Main Thread Tweak for the calling event, all other scripts will process at fast mode unless they also call this function'
; This does nothing if Main Thread Tweak is disabled
; EXAMPLE:
;
;Event SomeEvent
;    SomeQuest.doAThing() ; Is Fast, because DisableFastMode() was not called for this event, even if DisableFastMode() was called in OnActivate before executing this event
;EndEvent

;Event OnActivate(ObjectReference activator) 
;    if (PapyrusTweaks.IsPapyrusTweaksInstalled())
;        PapyrusTweaks.DisableFastMode()
;    endif
;    
;    SomeQuest.doAThing() ; Is Not Fast (aka normal mode), and every native function called in "doAThing" will also be normal mode
;
;    PapyrusTweaks.EnableFastMode()
;   
;    SomeQuest.doAThing() ; Is Fast, and every native function called in "doAThing" will also be fast
;       
;
;EndEvent
bool Function DisableFastMode() global native

; Re-enables Native Call Speed Up for just the current event that calls this function
; This does nothing if DisableFastMode() was not called in the current event. 
; In other words, this cannot be used to enable native call speed up if the user has it disabled in their INI settings
bool Function EnableFastMode() global native





