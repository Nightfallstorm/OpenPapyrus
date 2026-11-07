#include "VirtualMachine.h"

#include <utility>

#include "RawFuncCallQuery.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Util.h"

// TODO: Deduplicate
namespace
{
	// Same locking as the message queues' own Push/Pop: CAS 0 -> 1 to acquire, 1 -> 0 to release
	class MessageQueueLockGuard
	{
	public:
		explicit MessageQueueLockGuard(volatile std::uint32_t& a_lock) :
			lock(reinterpret_cast<volatile long*>(&a_lock))
		{
			while (_InterlockedCompareExchange(lock, 1, 0) != 0) {
				_mm_pause();
			}
		}

		~MessageQueueLockGuard() { _InterlockedCompareExchange(lock, 0, 1); }

		MessageQueueLockGuard(const MessageQueueLockGuard&) = delete;

		MessageQueueLockGuard& operator=(const MessageQueueLockGuard&) = delete;

	private:
		volatile long* lock;
	};
}

#undef GetObject
namespace Source::BSScript::Internal
{
	void VirtualMachine::DumpRunningStacksToLog()
	{
		// Original: BSTScrapSet<VMStackID> on the thread scrap heap
		std::unordered_set<VMStackID> dumpedStacks;

		// Zero-frame stacks are calls that haven't started: dump them with their pending call and remember them
		// so the running-stacks pass skips them. Stacks that already have frames are left to that pass.
		const auto dumpIfPending = [&](Stack* a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query) {
			if (a_stack->frames == 0) {
				dumpedStacks.insert(a_stack->stackID);
				DumpStackDebugInfo(a_stack, a_query.get(), errorLogger); // CALL(REL::VariantID(97754, 104492, 0x129bd90).offset(), void, Stack*, const BSTSmartPointer<IFuncCallQuery>&, ErrorLogger*)(a_stack, a_query, errorLogger);  // Stack::DumpDebugInfo
			}
		};

		// sub_14126b390 followed by the matching overflow array
		const auto dumpSuspendQueue = [&](BSTCommonStaticMessageQueue<SuspendedStack, 128>& a_queue, BSTArray<SuspendedStack>& a_overflow) {
			{
				MessageQueueLockGuard queueGuard(a_queue.lock);

				auto* entries = reinterpret_cast<SuspendedStack*>(a_queue.queueBuffer);
				std::uint32_t index = a_queue.popIdx;
				for (std::uint32_t remaining = a_queue.numEntries; remaining > 0; --remaining) {
					dumpIfPending(entries[index].stack.get(), entries[index].funcCallQuery);
					index = (index + 1) & 0x7f;
				}
			}

			for (auto& suspended : a_overflow) {
				dumpIfPending(suspended.stack.get(), suspended.funcCallQuery);
			}
		};

		{
			BSSpinLockGuard queueGuard(funcQueueLock);

			auto* queue = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
			{
				MessageQueueLockGuard listGuard(queue->lock);
				for (auto* node = queue->head; node != nullptr; node = node->next) {
					auto& message = *reinterpret_cast<FunctionMessage*>(node->elem);
					if (message.type == FunctionMessage::Type::kCall) {
						dumpIfPending(message.stack.get(), message.funcQuery);
					}
				}
			}

			for (auto& message : overflowFuncMsgs) {
				if (message.type == FunctionMessage::Type::kCall) {
					dumpIfPending(message.stack.get(), message.funcQuery);
				}
			}
		}

		{
			BSSpinLockGuard suspendGuard(suspendQueueLock);
			dumpSuspendQueue(*stacksToResume, *stacksToResumeOverflow);
			dumpSuspendQueue(*stacksToSuspend, *stacksToSuspendOverflow);
		}

		{
			BSSpinLockGuard runningGuard(runningStacksLock);
			for (auto& [stackID, stack] : allRunningStacks) {
				if (!dumpedStacks.contains(stackID)) {
					PrintStackTrace(stack.get(), errorLogger); // CALL(REL::VariantID(97753, 104491, 0x129b890).offset(), void, Stack*, ErrorLogger*)(stack.get(), errorLogger);  // PrintStackTrace
				}
			}
		}
	}
}