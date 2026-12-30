#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <vector>

#include "RE/F/FunctionMessage.h"
#include "RE/S/Stack.h"

// DIVERGENCE: Queue for the first native of new stacks (events, fragments, anything the game or a plugin dispatches).
/*
 * In vanilla, `Update` only starts the script function of a new stack, and its code runs in the tasklet jobs after `Update`. So the first native the script has to
 * queue runs in the next `Update` at the earliest, and whatever the game does in the rest of the frame is done by then. With the update window a worker can start the
 * function and hand over its first native while that same `Update` still runs.
 *
 * A stack is new if it was created since the last `Update` ended. A call it queues is kept here, and is served when the next `Update` starts. From then on the stack is not
 * new anymore and uses the update window like any other. So the game always gets to finish the frame it sent an event in before the first native of the handler runs.
 *
 * It is part of the function message queue, the VM counts its calls in `uiWaitingFunctionMessages` and moves them to the vanilla queue before a save.
 */

namespace Engine
{
	using namespace RE;
	using namespace RE::BSScript;

	class NewStackCallQueue
	{
	public:
		/**
		 * Whether a call from this stack has to wait for the next `Update`: the stack is new, and its script is already running. The call that starts the stack
		 * (no frames yet) never waits. Safe to call from any thread that owns the stack
		 */
		[[nodiscard]] bool MustWait(const Stack* a_stack) const noexcept;

		/**
		 * Notes a stack that was just created. The caller holds `runningStacksLock`
		 * @param a_nextStackID The ID the next stack will get
		 */
		void NoteStackCreated(VMStackID a_nextStackID) noexcept;

		/**
		 * `Update` starts: every call that waits here can run now. The caller holds `funcQueueLock`
		 */
		void MarkUpdateStart() noexcept { readyCalls = calls.size(); }

		/**
		 * `Update` is done running scripts: the stacks created up to now are not new anymore. The caller holds `runningStacksLock`
		 * @param a_nextStackID The ID the next stack will get
		 */
		void MarkUpdateEnd(VMStackID a_nextStackID) noexcept;

		/**
		 * Keeps the call if its stack must wait. The caller holds `funcQueueLock`
		 * @return false if the call belongs in the normal queue
		 */
		bool TryPush(const Internal::FunctionMessage& a_message);

		/**
		 * Takes the oldest call that waited for this `Update`. The caller holds `funcQueueLock`
		 * @return false if there is none
		 */
		bool TryPop(Internal::FunctionMessage& a_message);

		/**
		 * Removes and returns all calls, in order. The caller holds `funcQueueLock`
		 */
		std::vector<Internal::FunctionMessage> ExtractAll();

	private:
		// The stacks created since the last `Update` ended have the IDs [first, end). Both are in one atomic, so a worker never sees half of a change.
		// A range instead of only `first`, since a save can hold running stacks with a higher ID than the next one
		struct NewStacks
		{
			VMStackID first{ 0 };
			VMStackID end{ 0 };
		};
		std::atomic<NewStacks> newStacks{};

		std::deque<Internal::FunctionMessage> calls;
		std::size_t                           readyCalls{ 0 };  // How many of `calls`, from the front, were here when this `Update` started
	};
}
