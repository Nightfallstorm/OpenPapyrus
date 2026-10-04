#include "VirtualMachine.h"

#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Util.h"

namespace
{
	void TaskProcess(Source::BSScript::Internal::CodeTasklet* a_tasklet)
	{
		return a_tasklet->Process();
	}

}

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
		linker.SetLoader(a_callback);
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

		FormatAndPostError(errorLogger, foundStack.get(), a_severity, a_str);
	}

	void VirtualMachine::Update(float a_budget)
	{
		constexpr float kMessageBudgetFrac       = 0.45f;
		constexpr float kResetBudgetFrac         = 0.05f;
		constexpr float kArrayCleanupBudgetFrac  = 0.05f;
		constexpr float kObjectCleanupBudgetFrac = 0.05f;
		constexpr float kResumeBudgetFrac        = 0.40f;

		const float messageBudget       = kMessageBudgetFrac * a_budget;
		const float resetBudget         = kResetBudgetFrac * a_budget;
		const float arrayCleanupBudget  = kArrayCleanupBudgetFrac * a_budget;
		const float objectCleanupBudget = kObjectCleanupBudgetFrac * a_budget;
		const float resumeBudget        = kResumeBudgetFrac * a_budget;

		bool shouldSendStatsEvent = false;

		StatsEvent event {};

		BSSpinLockGuard freezeGuard(frozenStacksLock);
		const bool isFreezingOrFrozen = freezeState == FreezeState::kFreezing || freezeState == FreezeState::kFrozen;

		if (!freezeQuery->GetIsFrozen()) {
			if (isFreezingOrFrozen) {
				errorLogger->PostErrorImpl("VM is thawing...", Severity::kInfo);

				BSSpinLockGuard runningStacksGuard(runningStacksLock);
				for (const auto& [stackID, stack] : allRunningStacks) {
					if (stack->state != Stack::State::kRunning) {
						stack->freezeState = Stack::FreezeState::kUnfrozen;
					}
				}

				freezeState = FreezeState::kNotFrozen;
			}

			// ProcessResetQueue
			ProcessResetQueue(resetBudget);
			//CALL(0x1262BD0, void, BSScript::Internal::VirtualMachine*, float)(this, resetBudget);

			// ProcessMessageQueue
			CALL(0x1262EE0, void, BSScript::Internal::VirtualMachine*, float, uint32_t&, uint32_t&)(this, messageBudget, event.runningStacksCount, event.functionMsgCount);

			// ProcessResumeQueue
			CALL(0x1263160, void, BSScript::Internal::VirtualMachine*, float, uint32_t&)(this, resumeBudget, event.suspendedStacksCount);

			// ProcessArrayCleanup
			CALL(0x1263840, void, BSScript::Internal::VirtualMachine*, float)(this, arrayCleanupBudget);

			// ProcessObjectCleanup
			CALL(0x1263940, void, BSScript::Internal::VirtualMachine*, float, uint32_t&)(this, objectCleanupBudget, event.detachedObjectCount);

			BSSpinLockGuard typeInfoGuard(typeInfoLock);

			for (const auto& typeInfo : typesToUnload) {
				objectTypeMap.erase(typeInfo->name);
			}

			typesToUnload.clear();

			shouldSendStatsEvent = true;
		} else if (!isFreezingOrFrozen) {
			errorLogger->PostErrorImpl("VM is freezing...", Severity::kInfo);
			BSSpinLockGuard runningStacksGuard(runningStacksLock);

			for (const auto& [stackID, stack] : allRunningStacks) {
				stack->freezeState = Stack::FreezeState::kFreezing;
			}

			freezeState = FreezeState::kFreezing;
		} else if (CALL(0x1264FD0, bool, BSScript::Internal::VirtualMachine*)(this) && freezeState != FreezeState::kFrozen) {
			errorLogger->PostErrorImpl("VM is frozen", Severity::kInfo);
			freezeState = FreezeState::kFrozen;
		}

		if (shouldSendStatsEvent) {
			static_cast<BSTEventSource*>(this)->SendEvent(&event);
		}
	}

	void VirtualMachine::UpdateTasklets([[maybe_unused]] float a_budget)
	{
		if (vmTasks.empty()) {
			return;
		}

		// Copies tasklets locally, then clears the instance buffer
		BSTArray<CodeTasklet*> codeTasklets;
		for (auto tasklet : vmTasks) {
			codeTasklets.push_back(tasklet);
		}
		vmTasks.clear();

		// The tasklets will self-insert themselves back into the tasks as-needed
		for (const auto task : codeTasklets) {
			task->Process();
		}
	}

	void VirtualMachine::SetOverstressed(bool a_set) { overstressed = a_set; };

	bool VirtualMachine::IsCompletelyFrozen() const
	{
		BSSpinLockGuard guard(frozenStacksLock);
		return this->freezeState == FreezeState::kFrozen;
	}

	bool VirtualMachine::RegisterObjectType(VMTypeID a_typeID, const char* a_className)
	{
		auto classNameAsFixedString = BSFixedString(a_className);
		TLSTaskFlagGuard taskFlagGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard typeInfoGuard(typeInfoLock);

		BSFixedString className(a_className ? a_className : "");

		bool alreadyRegistered = false;

		// If className -> TypeID exists, it is already registered even if typeID -> className is not established
		// TODO: Investigate why that is the case after more RE
		if (objectTypeToTypeID.contains(className))
		{
			alreadyRegistered = true;
		}
		else
		{
			if (typeIDToObjectType.contains(a_typeID))
			{
				alreadyRegistered = true;
			}
			else
			{
				objectTypeToTypeID.insert({ className, a_typeID });
				typeIDToObjectType.insert({ a_typeID, className });
			}
		}
		return !alreadyRegistered;
	}

	bool VirtualMachine::GetScriptObjectType1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		TLSTaskFlagGuard taskFlagGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard typeInfoGuard(typeInfoLock);

		return GetOrLoadObjectTypeInfoNoLock(a_className, a_outTypeInfoPtr);
	}

	// Weirdly, this one does not have the taskFlag, should investigate
	bool VirtualMachine::GetScriptObjectType2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		BSSpinLockGuard typeInfoGuard(typeInfoLock);
		a_outTypeInfoPtr = nullptr;
		if (typeIDToObjectType.contains(a_typeID)) {
			const auto className = typeIDToObjectType.find(a_typeID)->second;
			return GetOrLoadObjectTypeInfoNoLock(className, a_outTypeInfoPtr);
		}

		return false;
	}

	bool VirtualMachine::GetScriptObjectTypeNoLoad1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const
	{
		TLSTaskFlagGuard taskFlagGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard typeInfoGuard(typeInfoLock);
		BREADCRUMB()
		return GetObjectTypeInfoNoLock(a_className, a_outTypeInfoPtr);
	}

	// Weirdly, this one does not have the taskFlag, should investigate
	bool VirtualMachine::GetScriptObjectTypeNoLoad2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const
	{
		BSSpinLockGuard typeInfoGuard(typeInfoLock);
		BREADCRUMB()
		a_outTypeInfoPtr = nullptr;
		if (typeIDToObjectType.contains(a_typeID)) {
			const auto className = typeIDToObjectType.find(a_typeID)->second;
			return GetObjectTypeInfoNoLock(className, a_outTypeInfoPtr);
		}

		return false;
	}

	bool VirtualMachine::GetTypeIDForScriptObject(const BSFixedString& a_className, VMTypeID& a_outTypeID) const
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard typeInfoGuard(typeInfoLock);

		if (objectTypeToTypeID.contains(a_className)) {
			a_outTypeID = objectTypeToTypeID.find(a_className)->second;
			return true;
		}

		return false;
	}
	void VirtualMachine::GetScriptObjectsWithATypeID(BSScrapArray<BSFixedString>& a_classes) const
	{
		BREADCRUMB()
		BSSpinLockGuard guard(typeInfoLock);

		a_classes.reserve(objectTypeToTypeID.size());

		for (const auto &[className, typeID] : objectTypeToTypeID) {
			a_classes.push_back(className);
		}
	}

	bool VirtualMachine::GetParentNativeType(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		BREADCRUMB()
		BSSpinLockGuard typeInfoGuard(typeInfoLock);
		a_outTypeInfoPtr = nullptr;

		if (GetOrLoadObjectTypeInfoNoLock(a_className, a_outTypeInfoPtr)) {
			const auto parentTypeInfo = a_outTypeInfoPtr->parentTypeInfo;

			if (parentTypeInfo != nullptr && objectTypeToTypeID.contains(parentTypeInfo->name)) {
				a_outTypeInfoPtr = parentTypeInfo;
				return true;
			}

		}

		return false;
	}

	bool VirtualMachine::TypeIsValid(const BSFixedString& a_className)
	{
		BREADCRUMB()
		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> typeInfo;
		bool resolved = GetScriptObjectType1(a_className, typeInfo);

		if (resolved && typeInfo != nullptr && typeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
			return true;
		}
		return false;
	}

	bool VirtualMachine::ReloadType(const char* a_className)
	{
		BREADCRUMB()
		BSSpinLockGuard guard(typeInfoLock);
		linker.allowRelinking = true;

		const BSFixedString className = a_className ? a_className : "";

		bool reloadSuccessful = false;
		if (linker.Process(className)) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			BSTSmartPointer<ObjectTypeInfo> typeInfo = nullptr;
			if (objectTypeMap.contains(a_className)) {
				typeInfo = objectTypeMap.find(a_className)->second;
			}

			if (typeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
				reloadSuccessful = true;
			}
		}

		linker.allowRelinking = false;
		return reloadSuccessful;
	}

	void VirtualMachine::TasksToJobs([[maybe_unused]] BSJobs::JobList& a_jobList)
	{
		BSSpinLockGuard guard(funcQueueLock);

		for (const auto& task : vmTasks) {
			CALL(0xC31D40, void, BSJobs::JobList&, void*, CodeTasklet*)(a_jobList, reinterpret_cast<void*>(TaskProcess), task);
		}

		vmTasks.clear();
	}

	bool VirtualMachine::CreateObject2(const BSFixedString& a_className, BSTSmartPointer<Object>& a_result)
	{
		const bool created = CreateObjectWithProperties(a_className, 0, a_result);
		if (created) {
			// Appears to initialize object's `OnInit` and call it?
			CALL(0x12648F0, void, VirtualMachine*, BSTSmartPointer<Object>&)(this, a_result);
		}

		return created;
	}

	bool VirtualMachine::CreateArray1(const TypeInfo& a_typeInfo, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr)
	{
		BSSpinLockGuard guard(arraysLock);

		TypeInfo::RawType rawType = a_typeInfo.GetRawType();
		if (a_typeInfo.IsLiteralArray()) {
			// Quick cast of literal array -> literal type
			rawType = static_cast<TypeInfo::RawType>(static_cast<uint32_t>(a_typeInfo.GetRawType()) - 0xA);
		} else if (a_typeInfo.IsObjectArray()) {
			// TODO: Should be more readable way than raw stripping of array bit
			rawType = (TypeInfo::RawType) (static_cast<std::uint64_t>(a_typeInfo.GetRawType()) & 0xfffffffffffffffe);
		}

		return CALL(0x1264EB0, bool, VirtualMachine*, const TypeInfo::RawType&, uint32_t, BSTSmartPointer<Array>&)(this, rawType, a_size, a_arrayPtr);
	}

	bool VirtualMachine::CreateArray2(TypeInfo::RawType a_typeID, const BSFixedString& a_className, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr)
	{
		BREADCRUMB()
		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> typeInfo = nullptr;

		if (a_typeID == TypeInfo::RawType::kObject) {
			bool created = GetScriptObjectType1(a_className, typeInfo);

			if (!created || typeInfo == nullptr) {
				return false;
			}
		}

		BSSpinLockGuard guard(arraysLock);
		return CALL(0x1264EB0, bool, VirtualMachine*, const TypeInfo::RawType&, uint32_t, BSTSmartPointer<Array>&)(this, typeInfo->GetRawType(), a_size, a_arrayPtr);
	}

	bool VirtualMachine::BindNativeMethod(IFunction* a_nativeFunc)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk17);

		auto className = a_nativeFunc->GetObjectTypeName();

		BSSpinLockGuard typeGuard(typeInfoLock);

		BSTSmartPointer<ObjectTypeInfo> typeInfo = nullptr;
		if (objectTypeMap.contains(className) && objectTypeMap.find(className)->second != nullptr) {
			typeInfo = objectTypeMap.find(className)->second;
		} else {
			auto newTypeInfo = new ObjectTypeInfo(className);
			typeInfo = BSTSmartPointer(newTypeInfo);
			objectTypeMap.emplace(className, newTypeInfo);
		}

		return CALL(0x123A6C0, bool, ObjectTypeInfo*, IFunction*, ErrorLogger*)(typeInfo.get(), a_nativeFunc, errorLogger);
	}

	void VirtualMachine::SetCallableFromTasklets1(const char* a_className, const char* a_stateName, const char* a_fnName, bool a_callable)
	{
		const BSFixedString className = a_className ? a_className : "";
		const BSFixedString stateName = a_stateName ? a_stateName : "";
		const BSFixedString functionName = a_fnName ? a_fnName : "";

		BSSpinLockGuard guard(typeInfoLock);
		if (!objectTypeMap.contains(className) || objectTypeMap.find(className)->second == nullptr) {
			if (stateName.empty()) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Type %s does not exist. Function %s in the empty state will not be flagged as callable from tasklets.", className.c_str(), functionName.c_str());
			} else {
				FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Type %s does not exist. Function %s in state %s will not be flagged as callable from tasklets.", className.c_str(), functionName.c_str(), stateName.c_str());
			}
			return;
		}

		const auto typeInfo = objectTypeMap.find(className)->second;

		BSTSmartPointer<IFunction> outFunc = nullptr;

		if (!stateName.empty()) {
			bool found = CALL(0x1237E10, bool, ObjectTypeInfo*, const BSFixedString&, const BSFixedString&, BSTSmartPointer<IFunction>&, bool)(typeInfo.get(), stateName, functionName, outFunc, false);

			if (found && outFunc != nullptr) {
				outFunc->SetCallableFromTasklets(a_callable);
				return;
			}

			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Function %s in state %s on type %s does not exist. Function will not be flagged as callable from tasklets.", functionName.c_str(), stateName.c_str(), className.c_str());
		} else {
			bool found = CALL(0x1237A50, bool, ObjectTypeInfo*, const BSFixedString&, BSTSmartPointer<IFunction>&, bool)(typeInfo.get(), functionName, outFunc, false);

			if (found && outFunc != nullptr) {
				outFunc->SetCallableFromTasklets(a_callable);
				return;
			}

			found = CALL(0x1237E10, bool, ObjectTypeInfo*, const BSFixedString&, const BSFixedString&, BSTSmartPointer<IFunction>&, bool)(typeInfo.get(), stateName, functionName, outFunc, false);

			if (found && outFunc != nullptr) {
				outFunc->SetCallableFromTasklets(a_callable);
				return;
			}

			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Function %s in the empty state on type %s does not exist. Function will not be flagged as callable from tasklets.", functionName.c_str(), className.c_str());
		}
	}

	void VirtualMachine::SetCallableFromTasklets2(const char* a_className, const char* a_fnName, bool a_callable)
	{
		SetCallableFromTasklets1(a_className, nullptr, a_fnName, a_callable);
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


	void VirtualMachine::RegisterForLogEvent(BSTEventSink<LogEvent>* logEventSink)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		errorLogger->AddEventSink(logEventSink);
	}

	// TODO: Uses TLS for some thread-local change. Reverse what this flag even means
	void VirtualMachine::UnregisterForLogEvent(BSTEventSink<LogEvent>* logEventSink)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		errorLogger->RemoveEventSink(logEventSink);
	}

	// TODO: Uses TLS for some thread-local change. Reverse what this flag even means
	void VirtualMachine::RegisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		this->AddEventSink(statsEventSink);
	}

	// TODO: Uses TLS for some thread-local change. Reverse what this flag even means
	void VirtualMachine::UnregisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		this->RemoveEventSink(statsEventSink);
	}

	VMHandle VirtualMachine::GetBoundHandle(const BSTSmartPointer<Object>& a_objPtr) const
	{
		BREADCRUMB()
		if (a_objPtr != nullptr) {
			return a_objPtr->GetHandle();
		}
		return handlePolicy->EmptyHandle();
	}

	bool VirtualMachine::TypeCanBeBound(const BSFixedString& a_className, const VMHandle a_handle)
	{
		if (a_handle == handlePolicy->EmptyHandle()) {
			return false;
		}

		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectTypeInfo;

		if (!GetScriptObjectType1(a_className, objectTypeInfo)) {
			return false;
		}

		VMTypeID typeId = 0;
		while (objectTypeInfo != nullptr) {
			if (GetTypeIDForScriptObject(objectTypeInfo->name, typeId)) {
				return handlePolicy->HandleIsType(typeId, a_handle);
			}
			objectTypeInfo = objectTypeInfo->parentTypeInfo;
		}

		return false;
	}

	void VirtualMachine::ProcessResetQueue(float a_budgetMS)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard guard(objectResetLock);

		const auto totalBudgetMicroseconds = static_cast<long long>(a_budgetMS * 1000); // budget in microseconds

		const auto startTime = std::chrono::steady_clock::now();

		// FIFO queue, reset each object in order following the budget
		for (auto it = objectsAwaitingReset.begin(); it != objectsAwaitingReset.end(); ) {
			auto currentTime = std::chrono::steady_clock::now();
			auto microSecondsElapsed = std::chrono::duration_cast<std::chrono::microseconds>(currentTime - startTime).count();
			if (microSecondsElapsed > totalBudgetMicroseconds) {
				break;
			}

			auto object = *it;

			CALL(0x1263C70, bool, VirtualMachine*, BSTSmartPointer<Object>&)(this, object);

			it = objectsAwaitingReset.erase(it);
		}
	}

	std::byte VirtualMachine::GetSaveGameVersion()
	{
		return saveGameVersion;
	}

	bool VirtualMachine::GetObjectTypeInfoNoLock(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfo) const
	{
		a_outTypeInfo = nullptr;

		if (objectTypeMap.contains(a_className)) {
			a_outTypeInfo = objectTypeMap.find(a_className)->second;
		}

		if (a_outTypeInfo != nullptr && a_outTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
			return true;
		}

		a_outTypeInfo = nullptr;
		return false;
	}

	bool VirtualMachine::GetOrLoadObjectTypeInfoNoLock(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfo)
	{
		a_outTypeInfo = nullptr;

		if (objectTypeMap.contains(a_className)) {
			a_outTypeInfo = objectTypeMap.find(a_className)->second;
		}

		if (a_outTypeInfo != nullptr && (a_outTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid || a_outTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedInvalid)) {
			return true;
		}


		linker.allowRelinking = false;
		if (linker.Process(a_className) && objectTypeMap.contains(a_className)) {
			a_outTypeInfo = objectTypeMap.find(a_className)->second;
			if (a_outTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
				return true;
			}
		}

		a_outTypeInfo = nullptr;
		return false;
	}

	void VirtualMachine::PushTask(CodeTasklet* a_tasklet)
	{
		BSSpinLockGuard funcQueueGuard(funcQueueLock);

		vmTasks.push_back(a_tasklet);
	}

	void VirtualMachine::FreezeStack(const BSTSmartPointer<Stack>& a_stack)
	{
		a_stack->freezeState = Stack::FreezeState::kFrozen;
		BSSpinLockGuard guard(frozenStacksLock);

		a_stack->nextStack = frozenStacks;
		frozenStacks = a_stack;

		frozenStacksCount++;
	}
}