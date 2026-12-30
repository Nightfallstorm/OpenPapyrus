#include "NewStackCallQueue.h"

namespace Engine
{
	bool NewStackCallQueue::MustWait(const Stack* a_stack) const noexcept
	{
		if (a_stack->frames == 0) {
			return false;
		}

		// Unsigned, so it also holds when the IDs wrap around
		const auto [first, end] = newStacks.load(std::memory_order_acquire);
		return a_stack->stackID - first < end - first;
	}

	void NewStackCallQueue::NoteStackCreated(VMStackID a_nextStackID) noexcept
	{
		// Every writer holds `runningStacksLock`, so nothing is lost between the load and the store
		newStacks.store({ .first = newStacks.load(std::memory_order_relaxed).first, .end = a_nextStackID }, std::memory_order_release);
	}

	void NewStackCallQueue::MarkUpdateEnd(VMStackID a_nextStackID) noexcept
	{
		newStacks.store({ .first = a_nextStackID, .end = a_nextStackID }, std::memory_order_release);
	}

	bool NewStackCallQueue::TryPush(const Internal::FunctionMessage& a_message)
	{
		if (!MustWait(a_message.stack.get())) {
			return false;
		}
		calls.push_back(a_message);
		return true;
	}

	bool NewStackCallQueue::TryPop(Internal::FunctionMessage& a_message)
	{
		if (readyCalls == 0) {
			return false;
		}
		a_message = calls.front();
		calls.pop_front();
		--readyCalls;
		return true;
	}

	std::vector<Internal::FunctionMessage> NewStackCallQueue::ExtractAll()
	{
		std::vector<Internal::FunctionMessage> allCalls(calls.begin(), calls.end());
		calls.clear();
		readyCalls = 0;
		return allCalls;
	}
}
