#include "VirtualMachine.h"

namespace Source::BSScript::Internal
{
	VirtualMachine::VirtualMachine(ErrorLogger* a_errorLogger, IMemoryPagePolicy* a_memoryPagePolicy, IObjectHandlePolicy* a_handlePolicy, ObjectBindPolicy* a_objectBindPolicy,
		IFreezeQuery* a_freezeQuery, IStackCallbackSaveInterface* a_stackCallbackSaveInterface, IProfilePolicy* a_profilePolicy, ISavePatcherInterface* a_savePatcherInterface) :
		errorLogger(a_errorLogger), memoryPagePolicy(a_memoryPagePolicy), handlePolicy(a_handlePolicy), objectBindPolicy(a_objectBindPolicy), freezeQuery(a_freezeQuery),
		stackCallbackSaveInterface(a_stackCallbackSaveInterface), profilePolicy(a_profilePolicy), savePatcherInterface(a_savePatcherInterface), linker(LinkerProcessor(errorLogger, &objectTypeMap))
	{
		// Potential overkill, but clearing all lists/maps/etc. just in case
		{
			objectTypeMap.clear();
			typeIDToObjectType.clear();
			objectTypeToTypeID.clear();
			typesToUnload.clear();
			overflowFuncMsgs.clear();
			vmTasks.clear();
			overflowSuspendArray1.clear();
			overflowSuspendArray2.clear();
			allRunningStacks.clear();
			objectsAwaitingReset.clear();
			objectTable.clear();
			arrayTable.clear();
			objectsAwaitingCleanup.clear();
			waitingLatentReturns.clear();
			attachedScripts.clear();
			arrays.clear();
			queuedUnbinds.clear();
		}

		// --- These require real VTables, and CLIB-NG does not implement the VFuncs so we must do hacky workarounds for now ----
		const auto BSTCommonLLMessageQueueVtblAddr = 0x18476C0;
		const auto funcMsgPoolPtr = reinterpret_cast<BSTStaticFreeList<FunctionMessage, 1024>*>(&funcMsgPool);
		const auto funcMsgQueuePtr = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
		funcMsgQueuePtr->freeList = funcMsgPoolPtr;
		funcMsgQueuePtr->tail = &funcMsgQueuePtr->head;
		*(reinterpret_cast<void**>(&funcMsgQueue)) = REL::Relocation<void*>(REL::Offset(BSTCommonLLMessageQueueVtblAddr)).get();

		const auto BSTCommonStaticMessageQueueVtblAddr = 0x1847770;
		*(reinterpret_cast<void**>(&suspendQueue1)) = REL::Relocation<void*>(REL::Offset(BSTCommonStaticMessageQueueVtblAddr)).get();
		*(reinterpret_cast<void**>(&suspendQueue2)) = REL::Relocation<void*>(REL::Offset(BSTCommonStaticMessageQueueVtblAddr)).get();
		// -----------------------------------------------------------------------------

		uiWaitingFunctionMessages = 0;
		overstressed = false;
		initialized = false;
		unk93D8 = 0;
		nextArrayToClean = 0;
		scriptCount = 0;
		arrayCount = 0;

		stacksToResume = reinterpret_cast<BSTCommonStaticMessageQueue<SuspendedStack, 128>*>(&suspendQueue1);
		stacksToResumeOverflow = &overflowSuspendArray1;
		stacksToSuspend = reinterpret_cast<BSTCommonStaticMessageQueue<SuspendedStack, 128>*>(&suspendQueue2);
		stacksToSuspendOverflow = &overflowSuspendArray2;

		objectBindPolicy->vm = this;
		objectBindPolicy->bindInterface = static_cast<IVMObjectBindInterface*>(this); // TODO: May need to verify this works
		initialized = true;
		linker.vm = this;
	}

	void VirtualMachine::SetLinkedCallback(ILoader* a_callback)
	{
		BSSpinLockGuard guard(typeInfoLock);
		reinterpret_cast<LinkerProcessor*>(&linker)->SetLoader(a_callback);
	}

	void VirtualMachine::TraceStack(const char* a_str, const VMStackID a_stackID, const Severity a_severity)
	{
		BSTSmartPointer<Stack> foundStack;
		{
			BSSpinLockGuard guard(runningStacksLock);

			for (const auto& [stackID, stack] : allRunningStacks) {
				if (stackID == a_stackID) {
					foundStack = stack;
					break;
				}
			}
		}

		char a_message[0x400];
		CALL(0x1240A50, void, Stack*, const char*, Severity, char*, size_t)(foundStack.get(), a_str, a_severity, a_message, sizeof(a_message));
		CALL(0x123FE90, void, ErrorLogger*, char*, Severity)(errorLogger, a_message, a_severity);
	}

	void VirtualMachine::UpdateTasklets([[maybe_unused]] float a_budget)
	{
		if (vmTasks.empty()) {
			return;
		}

		// Copies tasklets locally, then clears the instance buffer
		auto codeTasklets = vmTasks;
		vmTasks.clear();

		// The tasklets will self-insert themselves back into the tasks as-needed
		for (const auto task : codeTasklets) {
			// CodeTasklet::Process()
			CALL(0x1278110, void, CodeTasklet*)(task); // TODO: This uses TLS
		}
	}

	void VirtualMachine::SetOverstressed(bool a_set) { overstressed = a_set; };

	bool VirtualMachine::IsCompletelyFrozen() const
	{
		BSSpinLockGuard guard(frozenStacksLock);
		return this->freezeState == FreezeState::kFrozen;
	}

	bool VirtualMachine::IsWaitingOnLatent(VMStackID a_stackID) const
	{
		BSSpinLockGuard guard(runningStacksLock);
		return std::ranges::any_of(waitingLatentReturns, [a_stackID](const auto& pair) { return pair.first == a_stackID; });
	}

	ErrorLogger* VirtualMachine::GetErrorLogger() { return errorLogger; }
	IObjectHandlePolicy* VirtualMachine::GetObjectHandlePolicy1() { return handlePolicy; }
	IObjectHandlePolicy* VirtualMachine::GetObjectHandlePolicy2() const { return handlePolicy; }
	ObjectBindPolicy* VirtualMachine::GetObjectBindPolicy1() { return objectBindPolicy; }
	ObjectBindPolicy* VirtualMachine::GetObjectBindPolicy2() const { return objectBindPolicy; }
	ISavePatcherInterface* VirtualMachine::GetSavePatcherInterface() { return savePatcherInterface; }

	// TODO: Uses TLS for some thread-local change. Reverse what this flag even means
	void VirtualMachine::RegisterForLogEvent(BSTEventSink<LogEvent>* logEventSink)
	{
		const auto originalTaskFlag = GetStaticTLSData()->taskFlag;
		GetStaticTLSData()->taskFlag = 0x14;
		errorLogger->AddEventSink(logEventSink);
		GetStaticTLSData()->taskFlag = originalTaskFlag;
	}

	// TODO: Uses TLS for some thread-local change. Reverse what this flag even means
	void VirtualMachine::UnregisterForLogEvent(BSTEventSink<LogEvent>* logEventSink)
	{
		const auto originalTaskFlag = GetStaticTLSData()->taskFlag;
		GetStaticTLSData()->taskFlag = 0x14;
		errorLogger->RemoveEventSink(logEventSink);
		GetStaticTLSData()->taskFlag = originalTaskFlag;
	}

	// TODO: Uses TLS for some thread-local change. Reverse what this flag even means
	void VirtualMachine::RegisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink)
	{
		const auto originalTaskFlag = GetStaticTLSData()->taskFlag;
		GetStaticTLSData()->taskFlag = 0x14;
		this->AddEventSink(statsEventSink);
		GetStaticTLSData()->taskFlag = originalTaskFlag;
	}

	// TODO: Uses TLS for some thread-local change. Reverse what this flag even means
	void VirtualMachine::UnregisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink)
	{
		const auto originalTaskFlag = GetStaticTLSData()->taskFlag;
		GetStaticTLSData()->taskFlag = 0x14;
		this->RemoveEventSink(statsEventSink);
		GetStaticTLSData()->taskFlag = originalTaskFlag;
	}
}