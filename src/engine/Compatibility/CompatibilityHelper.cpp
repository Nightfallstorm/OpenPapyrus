#include "CompatibilityHelper.h"

#undef GetObject

using namespace RE;

namespace
{

	using DeferredFunctionTable = std::unordered_map<BSFixedString, std::unordered_set<BSFixedString>>;

	// Every function that is known to be non-callableFromTasklets, and defers their logic. Such
	// functions usually complete their logic later in the frame, but Open Papyrus's update window
	// allows game readers to run right away, which would see the game state before the logic applies
	// These functions are marked so any stack callers can run them in `Update`, but must wait a frame
	// before reading any game state. We don't know every reader function for a given defer function, so all native calls wait to be conservative
	//
	// Anything not deferred, and does not call into deferred logic, will still run at full speed. Anything that calls into defer, or calls on objects that
	// just had deferred logic executed, will get the vanilla frame wait. This should make any noted defer function work correctly for all existing scripts as-is
	// TODO: Long-term, investigate one-by-one to take out of this list where possible.
	// https://github.com/Nightfallstorm/OpenPapyrus/issues/5 <- Unit tests should also capture each function removed here to ensure script compatibility, changes
	// should not be removed from this list without a backing unit test to verify compatibility
	const DeferredFunctionTable& GetDeferredFunctions()
	{
		// NOTE: Some functions here may not truly be deferred, and would be safe to run already
		// This is a pre-cautionary list from a single AI pass, with most functions not confirmed with real testing. This list is more
		// cautious than needed by design. Long-term, each function will be thoroughly checked to see
		// what better, targeted fix could be applied, or removed outright if it is truly safe
		//
		// Every entry is in one of four groups, marked inside each class:
		//  - SKSE: read in the SKSE 2.3.1 source, queues its work and returns
		//  - Mod: read in the source of a third-party plugin, queues its work and returns
		//  - Verified: found to break scripts that poll for its result, or that run it back-to-back on one object (see the `Compatibility` README)
		//  - Inferred: found by a shallow scan of every `papyrus::` native in the SE database. AI-scanned and inferred. This doesn't outright confirm a specific function needs to be here

		// This table is not auto-formatted. It looks really weird to read under current formatting rules
		static const DeferredFunctionTable table{
			{ "Actor", {
				// SKSE: task queue (runs in `BSTaskPool::ProcessTasks`, later in the frame)
				"RegenerateHead",            // Head regeneration is queued
				"ChangeHeadPart",            // Head part list changes now, the loaded mesh is queued
				"ReplaceHeadPart",           // Queued
				"UpdateWeight",              // Queues a NiNode update, and the weight change is queued
				"SetExpressionPhoneme",      // Queued
				"SetExpressionModifier",     // Queued
				"ResetExpressionOverrides",  // Queued
				"QueueNiNodeUpdate",         // Game-side flag, applied next frame

				// Verified: start something the game finishes later, polled with `UI.IsMenuOpen`, `Utility.IsInMenuMode` or `GetAnimationVariable*`
				"OpenInventory",   // Opens the menu
				"ShowBarterMenu",  // Opens the menu (also queues a UI message in the scan)
				"DrawWeapon",      // Starts the draw animation
				"SheatheWeapon",   // Starts the sheathe animation

				// Verified: `RemoveSpell` only queues its removal (task pool, also in the scan) while `AddSpell` applies at once, so a back-to-back pair loses
				// the add. Perks and equip natives pair the same way on one object
				"RemoveSpell",
				"AddSpell",
				"RemovePerk",
				"AddPerk",
				"EquipItem",
				"UnequipItem",
				"UnequipItemSlot",
				"UnequipAll",

				// Verified: SKSE's versions skip an item that is still worn, and the unequip before them is applied later. A back-to-back pair loses the equip
				"EquipItemEx",
				"UnequipItemEx",
				"EquipItemById",

				// Verified: only sets a flag, and the combat ends later in the frame. A `StartCombat` or `SendAssaultAlarm` right after it is lost with it, which is what
				// `DGIntimidateAliasScript` does
				"StopCombat",

				// Verified: the kill is queued (task pool). `IsDead` and everything done to the body still see a living actor until then
				"Kill",
				"KillSilent",
				"EndDeferredKill",  // Queues the same kill if a lethal hit was held back since `StartDeferredKill`

				// Inferred: queued as a VM functor
				"AttachAshPile",
				"MoveToPackageLocation",
				"Resurrect",

				// Inferred: can queue on the task pool, with immediate or fallback paths
				"DispelSpell",
				"SetEyeTexture",
				"StartCombat",

				// Inferred: queued UI message
				"ShowGiftMenu"
			} },
			{ "Game", {
				// SKSE: task queue and request flags
				"UpdateTintMaskColors",  // Queued
				"UpdateHairColor",       // Queued
				"SaveGame",              // Request flag, the save happens later in the main loop
				"LoadGame",              // Request flag, the load happens later in the main loop

				// Verified: only stores the destination on the player, who travels at the start of the next frame. `RPDefault_CarriageSystem` compares the player's
				// location with the destination right after it, and calls `MoveTo` if they differ
				"FastTravel",

				// Inferred: queued as a VM functor
				"AddHavokBallAndSocketConstraint",
				"RemoveHavokConstraints",

				// Inferred: can queue on the task pool
				"ClearTempEffects",

				// Inferred: save request submitted to the save manager, completion not traced
				"RequestSave",
				"RequestAutosave",

				// Inferred: queued UI message, the menu opens later
				"ShowRaceMenu",
				"ShowLimitedRaceMenu",
				"ShowTitleSequenceMenu",
				"HideTitleSequenceMenu",
				"ShowTrainingMenu",
				"StartTitleSequence",
				"QuitToMainMenu"
			} },
			{ "ObjectReference", {
				// SKSE: task queue
				"SetHarvested",  // Flag is set now, the harvest model update is queued

				// Verified: starts a menu (container), dialogue (actor), door movement or furniture use, polled with `UI.IsMenuOpen`, `Utility.IsInMenuMode`,
				// `IsInDialogueWithPlayer` or `GetOpenState`
				"Activate",

				// Verified: returns the new reference, but its 3D is loaded later (task queue), polled with `Is3DLoaded`. A script that checks a fixed number of times
				// with no wait used up every try in one frame
				"PlaceAtMe",

				// Inferred: queued as a VM functor instead of completing in the call. Part of the work can still run inline, and `DisableNoWait` and
				// `EnableNoWait` queue as well, "NoWait" does not mean synchronous
				"ForceAddRagdollToWorld",
				"ForceRemoveRagdollFromWorld",
				"TetherToHorse",
				"AddItem",
				"ApplyHavokImpulse",
				"DamageObject",
				"Delete",  // Also has a task pool branch
				"Disable",
				"DisableNoWait",
				"DropObject",
				"Enable",
				"EnableNoWait",
				"MoveTo",
				"MoveToInteractionLocation",
				"MoveToMyEditorLocation",
				"MoveToNode",
				"RemoveItem",
				"Reset",
				"SetAngle",
				"SetMotionType",
				"SetPosition",
				"SetScale",

				// Inferred: can queue on the task pool, with inline paths. `Lock` changes the lock data inline and can queue related reference work
				"Lock",
				"PlayTerrainEffect",
				"PushActorAway",

				// Inferred: changes the marker state inline, queues the HUD notification
				"AddToMap"
			} },
			{ "EffectShader", {
				// Verified: queues the effect (task pool), while `Stop` only looks at effects that are already playing. A back-to-back pair leaves the effect on
				// forever, see `MQKillDragonScript` (a dragon's death)
				"Play"
			} },
			{ "VisualEffect", {
				// Verified: adds its effect the same way as `EffectShader.Play`
				"Play"
			} },
			{ "Scene", {
				// Verified: scene start is polled with `Scene.IsPlaying`
				"Start",
				"Stop" // Unverified, but added to pair with `Start` to be safe
			} },
			{ "Debug", {
				// Verified: starts an animation, polled with `GetAnimationVariable*`.
				"SendAnimationEvent",

				// Inferred: queued UI message
				"MessageBox"
			} },
			{ "Message", {
				// Inferred: queued UI message
				"Show"
			} },
			{ "Keyword", {
				// Inferred: story event appended to the story manager's pending list, consumer timing not traced
				"SendStoryEvent",
				"SendStoryEventAndWait"
			} },
			{ "Quest", {
				// Inferred: inline state change, and on some paths a story manager pending list insertion
				"Reset",
				"SetCurrentStageID",
				"Start",
				"Stop" // Verified: "Buy a Round In Inns" mod breaks without this deferred marked
			} },
			{ "Scroll", {
				// Inferred: queued as a VM functor
				"Cast"
			} },
			{ "Spell", {
				// Inferred: queued as a VM functor
				"Cast",
				"RemoteCast"
			} },
			{ "Faction", {
				// Inferred: queued as a VM functor
				"SendPlayerToJail"
			} },
			{ "Weapon", {
				// Inferred: can queue on the task pool, the native also picks a direct firing path
				"Fire"
			} },
			{ "Weather", {
				// Inferred: can queue on the task pool
				"ForceActive"
			} },
			{ "Cell", {
				// Inferred: the game warns that resetting a loaded or buffered cell is postponed. Full timing not resolved
				"Reset"
			} },
			{ "NetImmerse", {
				// SKSE: task queue. The transform is written now, the world data refresh is queued
				"SetNodeLocalPositionX",
				"SetNodeLocalPositionY",
				"SetNodeLocalPositionZ",
				"SetNodeLocalPosition",
				"SetNodeLocalRotationEuler",
				"SetNodeLocalRotationMatrix",
				"SetNodeScale"
			} },
			{ "UI", {
				// SKSE: UI queue (runs in `UIManager::ProcessCommands`) and UI messages
				"InvokeBool",
				"InvokeInt",
				"InvokeFloat",
				"InvokeString",
				"InvokeBoolA",
				"InvokeIntA",
				"InvokeFloatA",
				"InvokeStringA",
				"InvokeForm",
				"OpenCustomMenu",  // Queues a menu message, polled with `UI.IsMenuOpen` (also verified from a script that broke)
				"CloseCustomMenu"  // Queues a menu message
			} },
			{ "UICallback", {
				// SKSE: queues the callback on the UI queue
				"Send"
			} },
			{ "Input", {
				// SKSE: buffered DirectInput events, consumed on the next input poll
				"TapKey",
				"HoldKey",
				"ReleaseKey"
			} },

			// SKSE: each registered handler is queued as a new VM event
			{ "ModEvent", { "Send" } },
			{ "Form", { "SendModEvent" } },
			{ "Alias", { "SendModEvent" } },
			{ "ActiveMagicEffect", { "SendModEvent" } },

			// Mod (ConsoleUtilSSE): `SetSelectedReference` with a reference only queues a console UI message (`UIMessageQueue::AddMessage`)
			{ "ConsoleUtil", { "SetSelectedReference" } }
		};

		return table;
	}

	[[nodiscard]] bool IsDeferredFunction(const BSScript::IFunction* a_function)
	{
		const auto& table = GetDeferredFunctions();

		const auto classIt = table.find(a_function->GetObjectTypeName());
		return classIt != table.end() && classIt->second.contains(a_function->GetName());
	}

	/**
	 * Whether the call is the first one of a dialogue fragment (`TIF_...`, a script that extends `TopicInfo`)
	 */
	[[nodiscard]] bool StartsDialogueFragment(const BSScript::IFunction* a_function, const BSTSmartPointer<BSScript::Stack>& a_stack)
	{
		if (a_stack->frames != 1 || a_function->GetIsNative() || !a_stack->top->self.IsObject()) {
			return false;
		}

		static const BSFixedString topicInfo("TopicInfo");

		const auto object = a_stack->top->self.GetObject();
		for (auto type = object != nullptr ? object->GetTypeInfo() : nullptr; type != nullptr; type = type->GetParent()) {
			if (type->GetName() == topicInfo.c_str()) {
				return true;
			}
		}
		return false;
	}
}

namespace Engine
{
	bool CompatibilityHelper::IsBlockedForUpdateWindow(const IFunction* a_function, const BSTSmartPointer<Stack>& a_stack) const
	{
		const bool anyWorkerCalls = hasWorkerCalls.load(std::memory_order_acquire);
		if (stacksCallingDeferredLogic.empty() && sensitiveObjectsCalled.empty() && !anyWorkerCalls) {
			return false;
		}

		if (!a_function->GetIsNative() || a_function->CanBeCalledFromTasklets()) {
			// All script function calls are fully compatible
			// Tasklet natives are OK from a general concept, but it is not confirmed if any tasklet native could
			// read a part of game state that a non-tasklet defers in an unexpected way
			return false;
		}

		if (anyWorkerCalls) {
			BSSpinLockGuard guard(workerCallsLock);
			if (workerStacksCallingDeferredLogic.contains(a_stack.get())) {
				return true;
			}
		}

		if (stacksCallingDeferredLogic.contains(a_stack.get())) {
			// The stack must wait until the next frame to keep running, so the deferred logic completes
			return true;
		}

		if (!sensitiveObjectsCalled.empty()) {
			const auto object = a_stack->top->self.IsObject() ? a_stack->top->self.GetObject() : nullptr;

			if (object != nullptr) {
				if (sensitiveObjectsCalled.contains(object->GetHandle())) {
					// A different stack called a deferred function on a sensitive object. This stack must wait for that defer to finish
					return true;
				}
			}
		}


		return false;
	}

	void CompatibilityHelper::NoteFunctionCall(const IFunction* a_function, const BSTSmartPointer<Stack>& a_stack)
	{
		if (StartsDialogueFragment(a_function, a_stack)) {
			// DIVERGENCE: The game sends the first line's begin event and the request to open the Dialogue Menu together. In vanilla the first native of the fragment runs in
			// the next `Update`, when the menu is open. In the update window it would run in this one, before the menu opens
			stacksCallingDeferredLogic.insert(a_stack.get());
			return;
		}

		if (IsDeferredFunction(a_function)) {
			stacksCallingDeferredLogic.insert(a_stack.get());

			const auto object = a_stack->top->self.IsObject() ? a_stack->top->self.GetObject() : nullptr;

			if (object != nullptr) {
				sensitiveObjectsCalled.insert(object->GetHandle());
			}
		}
	}

	void CompatibilityHelper::NoteWorkerCall(const IFunction* a_function, const BSTSmartPointer<Stack>& a_stack)
	{
		if (a_function->GetIsNative() && IsDeferredFunction(a_function)) {
			BSSpinLockGuard guard(workerCallsLock);
			workerStacksCallingDeferredLogic.insert(a_stack.get());
			hasWorkerCalls.store(true, std::memory_order_release);
		}
	}

	void CompatibilityHelper::MarkUpdateStart()
	{
		if (hasWorkerCalls.load(std::memory_order_acquire)) {
			BSSpinLockGuard guard(workerCallsLock);
			workerStacksCallingDeferredLogic.clear();
			hasWorkerCalls.store(false, std::memory_order_release);
		}

		stacksCallingDeferredLogic.clear();
		sensitiveObjectsCalled.clear();
	}
}