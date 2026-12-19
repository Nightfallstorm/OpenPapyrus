#pragma once

#include <atomic>
#include <unordered_set>

namespace Engine
{
	using namespace RE;
	using namespace RE::BSScript;
	/**
	 * Logic to help OpenPapyrus slow down in specific cases as edge cases are found. This is a bandaid fix for existing scripts and compatibility of existing Skyrim functions
	 * TODO: Long-term, preferably fix the identified functions here and remove them here as they are fixed
	 * (example: `RemoveSpell` defers the actual removal, while `AddSpell` runs immediately. A hook could ensure both defer, or both run immediately in the correct order in all cases)
	 * Such fixes is outside Open Papyrus, and be best off as a `Open Papyrus Helper` mod. Fixing it this way will allow these compatibility pairings to be removed
	 * The actual design is still to be decided, and an argument can be made to keep such fixing in this repo
	 */
	class CompatibilityHelper
	{
	public:
		/**
		 * Checks under current conditions if a function can be invoked, or a delay is required to match vanilla
		 * @param a_function function to check
		 * @param a_stack stack the function calls under
		 * @return true if the stack should be delayed to retry later. False if the function the stack calls can be invoked now
		 */
		[[nodiscard]] bool IsBlockedForUpdateWindow(const IFunction* a_function, const BSTSmartPointer<Stack>& a_stack) const;

		/**
		 * Notes that a function was called in `Update` for tracking
		 * @param a_function The function that was called in `Update` or update window from `Update`
		 * @param a_stack The stack the function calls under
		 */
		void NoteFunctionCall(const IFunction* a_function, const BSTSmartPointer<Stack>& a_stack);

		/**
		 * Same as `NoteFunctionCall`, for a native that a tasklet worker runs itself. Safe to call from any thread
		 * @param a_function The function the worker is about to call
		 * @param a_stack The stack the function calls under
		 */
		void NoteWorkerCall(const IFunction* a_function, const BSTSmartPointer<Stack>& a_stack);

		void MarkUpdateStart();

	private:
		// Set of stacks that called deferred logic in a given frame. These stacks are disallowed from making future calls for the remainder
		// of the frame, to allow that deferred logic to complete normally before the script re-checks the game state. This prevents any logic
		// that could read game state too early from breaking for single-script setups (OpenCustomMenu -> IsMenuOpen for example)
		// Raw pointer to avoid atomics for performance, and the stack is only ever used for pointer comparison checks
		std::unordered_set<Stack*> stacksCallingDeferredLogic{};

		// List of objects called in a given update pass, by handle.
		// Sensitive functions called to different handles are valid, but calls to the same object that are sensitive must delay
		// While overblocking, this prevents potential cross-script breakages with game reading functions when logic is still deferred
		// for an object
		std::unordered_set<VMHandle> sensitiveObjectsCalled{};

		// Like `stacksCallingDeferredLogic`, filled by workers. The flag keeps the lock out of the way while no worker noted anything
		mutable BSSpinLock         workerCallsLock{};
		std::unordered_set<Stack*> workerStacksCallingDeferredLogic{};
		std::atomic_bool           hasWorkerCalls{ false };
	};
}
