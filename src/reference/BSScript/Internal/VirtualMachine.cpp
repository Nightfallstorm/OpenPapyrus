#include "VirtualMachine.h"

#include "RawFuncCallQuery.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Util.h"

#undef GetObject // For BSScript::Variable::GetObject
namespace
{
	using namespace RE;
	using namespace RE::BSScript;

	// sub_14126d230 - round-robin cleanup: examines the element at the saved cursor first, erases what the predicate accepts,
	// stops after one full lap or when the time budget runs out (budget <= 0 is unlimited), and saves the cursor for the next call
	template <class T, class Predicate>
	void RoundRobinCleanup(float a_budgetMS, BSTArray<T>& a_array, std::uint32_t& a_cursor, Predicate a_shouldErase)
	{
		const auto startTime = std::chrono::steady_clock::now();
		const auto budget = std::chrono::duration<float, std::milli>(a_budgetMS);

		bool empty = a_array.empty();
		if (a_cursor >= a_array.size()) {
			a_cursor = a_array.size() - 1;  // wraps to 0xFFFFFFFF for an empty array, like the original
		}

		auto cur = a_cursor;
		while (!empty) {
			if (!a_shouldErase(a_array[cur])) {
				++cur;
			} else {
				a_array.erase(&a_array[cur]);  // the smart pointer releases the array's reference (original: decrement + free on zero)
				empty = a_array.empty();
				if (!empty && a_cursor >= a_array.size()) {
					a_cursor = a_array.size() - 1;
				}
			}

			if (cur >= a_array.size()) {
				cur = 0;
			}
			if (cur == a_cursor) {
				break;
			}
			if (a_budgetMS > 0.0f && std::chrono::steady_clock::now() - startTime > budget) {
				break;
			}
		}
		a_cursor = cur;
	}

	void TaskProcess(void* a_tasklet)
	{
		const auto tasklet = reinterpret_cast<Source::BSScript::Internal::CodeTasklet*>(a_tasklet);
		return tasklet->Process();
	}

	/*Noting divergence from original Skyrim. We pass stack and errorlogger manually to avoid the logging in `AttemptFunctionCall`
	 * This means each individual argument error is its own full stack error log.
	*/
	bool ValidateSignatureAndFixupNones(const BSTSmartPointer<IFunction>& a_func, BSScrapArray<Variable>& a_args, ErrorLogger* a_errorLogger, const BSTSmartPointer<Stack>& a_stack)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

	    const auto expected = a_func->GetParamCount();
	    const auto actual = a_args.size();

	    if (expected != actual) {
	    	Source::BSScript::FormatAndPostError(a_errorLogger, a_stack, ErrorLogger::Severity::kError, "Incorrect number of arguments passed. Expected %u, got %u. ", expected, actual);
	        return false;
	    }

		bool validArgs = true;

	    for (std::uint32_t i = 0; i < expected; ++i) {
	        BSFixedString paramName = "";
	        TypeInfo paramType{};
	        a_func->GetParam(i, paramName, paramType);

	        Variable& arg = a_args[i];

	    	if (arg.GetType() == paramType) {
	    		continue;
	    	}

            if (!arg.IsNoneObject()) {   // "rax_7 == 0" case, after the array/bit-trick normalization
            	Source::BSScript::FormatAndPostError(a_errorLogger, a_stack, ErrorLogger::Severity::kError, "Type mismatch for argument %u. ", i + 1);
                validArgs = false;
            } else {
                if (paramType.GetUnmangledRawType() == TypeInfo::RawType::kObject) {
                	a_args[i] = Variable(paramType);
                } else {
                	Source::BSScript::FormatAndPostError(a_errorLogger, a_stack, ErrorLogger::Severity::kWarning, "Passing NONE to non-object argument %u. ", i + 1);
                }
            }
	    }

	    return validArgs;
	}

	bool ObjectHasPathTo(const BSTSmartPointer<Object>& a_currentObject, BSTSmartPointer<Object>& target, std::unordered_set<const void*>& visited, int depthBudget, VMHandle emptyHandle);

	bool ArrayHasPathTo(const BSTSmartPointer<Array>& a_array, BSTSmartPointer<Object>& target, std::unordered_set<const void*>& visited, int depthBudget, VMHandle emptyHandle)
	{
		bool found = false;
		for (auto& elem : *a_array) {
			if (elem.GetType().GetUnmangledRawType() == TypeInfo::RawType::kObject && elem.GetObject() != nullptr) {
				auto obj = elem.GetObject();
				if (obj == target) {
					found = true;
				} else if (depthBudget != 0 && visited.insert(obj.get()).second) {
					found |= ObjectHasPathTo(obj, target, visited, depthBudget, emptyHandle);   // unchanged depth -- matches the disassembly exactly
				}
			}
		}
		return found;
	}

	bool ObjectHasPathTo(const BSTSmartPointer<Object>& a_currentObject, BSTSmartPointer<Object>& target, std::unordered_set<const void*>& visited, int depthBudget, const VMHandle emptyHandle)
	{
		if (a_currentObject->GetHandle() != emptyHandle) {
			return false;
		}

		bool found = false;
		auto numVars = a_currentObject->type->GetTotalNumVariables();
		for (auto& var : std::span(a_currentObject->variables, numVars)) {
			switch (var.GetType().GetUnmangledRawType()) {
			case TypeInfo::RawType::kObjectArray:
				if (var.GetArray() != nullptr) {
					auto arr = var.GetArray();
					if (visited.insert(arr.get()).second) {
						found |= ArrayHasPathTo(arr, target, visited, depthBudget - 1, emptyHandle);   // sub_1412425a0
					}
				}
				break;
			case TypeInfo::RawType::kObject:
				if (var.GetObject() != nullptr) {
					auto obj = var.GetObject();
					if (obj == target) {
						found = true;
					} else if (depthBudget > 0 && visited.insert(obj.get()).second) {
						found |= ObjectHasPathTo(obj, target, visited, depthBudget - 1, emptyHandle);
					}
				}
				break;
			default:
				break;
			}
		}
		return found;
	}

	void BreakObjectCircularReferences(BSTSmartPointer<Object>& a_object, const VMHandle emptyHandle)
	{
		const auto numVars = a_object->type->GetTotalNumVariables();
		if (numVars == 0) return;

		// Hold onto last object/array as part of the circular search
		BSTSmartPointer<Object> pendingObjectRelease = nullptr;
		BSTSmartPointer<Array>  pendingArrayRelease = nullptr;

		for (auto& var : std::span(a_object->variables, numVars)) {
			auto visited = std::unordered_set<const void*>();
			switch (var.GetType().GetUnmangledRawType()) {
			case TypeInfo::RawType::kObject:
				if (var.GetObject() != nullptr &&
					(var.GetObject() == a_object || ObjectHasPathTo(var.GetObject(), a_object, visited, 2, emptyHandle))) {
					pendingObjectRelease = var.GetObject();
					var = Variable(var.GetType());
					}
				break;
			case TypeInfo::RawType::kObjectArray:
				if (var.GetArray() != nullptr && ArrayHasPathTo(var.GetArray(), a_object, visited, 2, emptyHandle)) {
					pendingArrayRelease = var.GetArray();
					var = Variable(var.GetType());
				}
				break;
			default:
				break;
			}
		}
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
			sinks.clear();
		}

		// --- TODO: These require real VTables, and CLIB-NG does not implement the VFuncs so we must do hacky workarounds for now ----
		auto BSTCommonLLMessageQueueVtblAddr = REL::VariantID(302431, 252617, 0x18e2058);

		const auto funcMsgQueuePtr = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
		*(reinterpret_cast<void**>(&funcMsgQueue)) = REL::Relocation<void*>(REL::Offset(BSTCommonLLMessageQueueVtblAddr.offset())).get();
		funcMsgQueuePtr->lock = 0;
		funcMsgQueuePtr->freeList = &funcMsgPool;
		funcMsgQueuePtr->head = nullptr;
		funcMsgQueuePtr->tail = &funcMsgQueuePtr->head;

		auto BSTCommonStaticMessageQueueVtblAddr = REL::VariantID(302433, 252629, 0x18e2108);
		std::memset(&suspendQueue1, 0, sizeof(suspendQueue1));
		std::memset(&suspendQueue2, 0, sizeof(suspendQueue2));
		*(reinterpret_cast<void**>(&suspendQueue1)) = REL::Relocation<void*>(REL::Offset(BSTCommonStaticMessageQueueVtblAddr.offset())).get();
		*(reinterpret_cast<void**>(&suspendQueue2)) = REL::Relocation<void*>(REL::Offset(BSTCommonStaticMessageQueueVtblAddr.offset())).get();
		// -----------------------------------------------------------------------------

		uiWaitingFunctionMessages = 0;
		overstressed = false;
		initialized = false;
		nextObjectToClean = 0;
		nextArrayToClean = 0;
		scriptCount = 0;
		arrayCount = 0;

		stacksToResume = reinterpret_cast<BSTCommonStaticMessageQueue<SuspendedStack, 128>*>(&suspendQueue1);
		stacksToResumeOverflow = &overflowSuspendArray1;
		stacksToSuspend = reinterpret_cast<BSTCommonStaticMessageQueue<SuspendedStack, 128>*>(&suspendQueue2);
		stacksToSuspendOverflow = &overflowSuspendArray2;

		writableStringTable.indexSize = StringIndexSize::kLarge; // Table fully 0-initialized, outside of this

		objectBindPolicy->vm = reinterpret_cast<RE::BSScript::IVirtualMachine*>(this);
		objectBindPolicy->bindInterface = static_cast<IVMObjectBindInterface*>(this);
		initialized = true;
		linker.vm = this;

#ifdef STRICT_VM_ACCESS
		auto* trapStart = originalLayoutTrap;
		assert(reinterpret_cast<std::byte*>(trapStart) - reinterpret_cast<std::byte*>(this) == kTrapOffset);  // bases end at 0x80
		assert(reinterpret_cast<std::uintptr_t>(trapStart) % kPageSize == 0);

		DWORD old;
		VirtualProtect(trapStart, kTrapSize, PAGE_NOACCESS, &old);
		//AddVectoredExceptionHandler(1, &TrapAnnotator);
#endif
	}

	RE_COMPLETE void VirtualMachine::SetLinkedCallback(ILoader* a_callback)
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

		FormatAndPostError(errorLogger, foundStack, a_severity, a_str);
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

		{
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

				ProcessResetQueue(resetBudget);

				ProcessMessageQueue(messageBudget, event.runningStacksCount, event.functionMsgCount);

				ProcessResumeQueue(resumeBudget, event.suspendedStacksCount);

				ProcessArrayCleanup(arrayCleanupBudget);

				ProcessObjectCleanup(objectCleanupBudget, event.detachedObjectCount);

				BSSpinLockGuard typeInfoGuard(typeInfoLock);

				// A queued type is only unloaded once nothing else references it (the queue and objectTypeMap each hold one reference).
				// Types still in use stay queued for a later pass.
				for (std::uint32_t i = 0; i < typesToUnload.size();) {
					if (typesToUnload[i]->GetRefCount() > 2) {
						++i;
						continue;
					}

					// Original takes a reference on the mapped value so it survives both erases below
					BSTSmartPointer<ObjectTypeInfo> mapped = nullptr;
					if (const auto it = objectTypeMap.find(typesToUnload[i]->name); it != objectTypeMap.end()) {
						mapped = it->second;
					}
					// Only erase the map entry if it is this very type (a newer link of the same name must survive)
					if (mapped == typesToUnload[i]) {
						objectTypeMap.erase(typesToUnload[i]->name);
					}

					typesToUnload.erase(&typesToUnload[i]);
				}

				if (typesToUnload.empty()) {
					typesToUnload.shrink_to_fit();  // original releases the array storage once empty
				}

				shouldSendStatsEvent = true;
			} else if (!isFreezingOrFrozen) {
				errorLogger->PostErrorImpl("VM is freezing...", Severity::kInfo);
				BSSpinLockGuard runningStacksGuard(runningStacksLock);

				for (const auto& [stackID, stack] : allRunningStacks) {
					stack->freezeState = Stack::FreezeState::kFreezing;
				}

				freezeState = FreezeState::kFreezing;
			} else if (AllStacksFrozen() && freezeState != FreezeState::kFrozen) {
				errorLogger->PostErrorImpl("VM is frozen", Severity::kInfo);
				freezeState = FreezeState::kFrozen;
			}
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

	RE_COMPLETE void VirtualMachine::SetOverstressed(bool a_set) { overstressed = a_set;};

	RE_COMPLETE bool VirtualMachine::IsCompletelyFrozen() const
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

	void VirtualMachine::TasksToJobs(BSJobs::JobList& a_jobList)
	{
		BSSpinLockGuard guard(funcQueueLock);

		for (const auto& task : vmTasks) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk59);
			auto jobInstance = BSJobs::JobListLocal::JobInstance();
			jobInstance.func = TaskProcess;
			jobInstance.data = task;
			a_jobList.jobList->jobArray.emplace_back(jobInstance);
		}

		vmTasks.clear();
	}

	bool VirtualMachine::CreateObjectWithProperties(const BSFixedString& a_className, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, BSTSmartPointer<Object>& a_result)
	{
		bool created = CreateObjectWithProperties(a_className, a_propertyMap.size() , a_result);
		if (created) {
			created &= InitObjectProperties(a_result, a_propertyMap, false);
		}

		return created;
	}

	bool VirtualMachine::CreateObjectWithoutProperties(const BSFixedString& a_className, BSTSmartPointer<Object>& a_result)
	{
		const bool created = CreateObjectWithProperties(a_className, 0, a_result);
		if (created) {
			DispatchObjectInit(a_result);
		}

		return created;
	}

	bool VirtualMachine::CreateArray1(const TypeInfo& a_arrayTypeInfo, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr)
	{
		BSSpinLockGuard guard(arraysLock);
		return CreateArrayNoLock(a_arrayTypeInfo.GetElementTypeOfArray(), a_size, a_arrayPtr);
	}

	bool VirtualMachine::CreateArray2(const TypeInfo::RawType a_elementTypeID, const BSFixedString& a_className, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr)
	{
		BREADCRUMB()
		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectTypeInfo = nullptr;

		if (a_elementTypeID == TypeInfo::RawType::kObject) {
			bool created = GetScriptObjectType1(a_className, objectTypeInfo);

			if (!created || objectTypeInfo == nullptr) {
				return false;
			}
		}

		BSSpinLockGuard guard(arraysLock);
		return CreateArrayNoLock(TypeInfo(objectTypeInfo->GetRawType()), a_size, a_arrayPtr);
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
			objectTypeMap.insert_or_assign(className, typeInfo);
		}

		return typeInfo->BindNativeMethod(a_nativeFunc, errorLogger);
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
			bool found = typeInfo->LookupMemberFunction(stateName, functionName, outFunc, false);

			if (found && outFunc != nullptr) {
				outFunc->SetCallableFromTasklets(a_callable);
				return;
			}

			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Function %s in state %s on type %s does not exist. Function will not be flagged as callable from tasklets.", functionName.c_str(), stateName.c_str(), className.c_str());
		} else {
			bool found = typeInfo->LookupStaticFunction(functionName, outFunc, false);

			if (found && outFunc != nullptr) {
				outFunc->SetCallableFromTasklets(a_callable);
				return;
			}

			found = typeInfo->LookupMemberFunction(stateName, functionName, outFunc, false);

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

	void VirtualMachine::ForEachBoundObject(VMHandle a_handle, IForEachScriptObjectFunctor* a_functor)
	{
		BSSpinLockGuard guard(attachedScriptsLock);
		if (!attachedScripts.contains(a_handle)) {
			return;
		}

		const auto attachedObjects = &attachedScripts.find(a_handle)->second;

		auto result = IForEachScriptObjectFunctor::ForEachResult::kContinue;
		for (const auto& object : *attachedObjects) {
			if (result == IForEachScriptObjectFunctor::ForEachResult::kStop) {
				break;
			}
			result = a_functor->Visit(object.get());
		}
	}

	bool VirtualMachine::FindBoundObject(const VMHandle a_handle, const char* a_className, BSTSmartPointer<Object>& a_result) const
	{
		BSSpinLockGuard guard(attachedScriptsLock);
		return FindBoundObjectNoLock(a_handle, a_className, a_result, false);
	}

	void VirtualMachine::MoveBoundObjects(const VMHandle a_from, VMHandle a_to)
	{
		if (a_from == a_to) {
			// No work needed
			return;
		}

		BSSpinLockGuard guard(attachedScriptsLock);

		// First, discard a_to's stale contents
		if (attachedScripts.find(a_to) != attachedScripts.end()) {
			for (auto& script : attachedScripts.find(a_to)->second) {
				script->ReleaseProperties();
			}
			attachedScripts.erase(a_to);
		}

		// Second, extract a_from's scripts and move each handle
		auto it = attachedScripts.find(a_from);
		if (it != attachedScripts.end()) {
			auto attachedScriptsToMove = std::move(it->second);
			for (auto& script : attachedScriptsToMove) {
				script.get()->handleRef.ChangeHandle(a_to);
			}
			attachedScripts.erase(it);
			attachedScripts.emplace(a_to, std::move(attachedScriptsToMove)); // move into the map, not copy
		}
	}

	void VirtualMachine::ResetAllBoundObjects(const VMHandle a_handle)
	{
		if (a_handle == handlePolicy->EmptyHandle()) {
			return;
		}

		BSSpinLockGuard resetGuard(objectResetLock);
		BSSpinLockGuard attachedScriptsGuard(attachedScriptsLock);

		if (attachedScripts.find(a_handle) != attachedScripts.end()) {
			for (auto& script : attachedScripts.find(a_handle)->second) {
				if (script.get() != nullptr && !script.get()->IsPendingReset()) {
					script->LockPendingReset();
					objectsAwaitingReset.emplace_back(script.get());
				}
			}
		}
	}

	bool VirtualMachine::CastObject(const BSTSmartPointer<Object>& a_fromObjPtr, const BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_toTypeInfoPtr, BSTSmartPointer<Object>& a_toObjPtr)
	{
		a_toObjPtr = nullptr;

		// First Pass: Static cast through parent hierarchy
		auto currentType = a_fromObjPtr->type;

		while (currentType != nullptr) {
			if (currentType == a_toTypeInfoPtr) {
				a_toObjPtr = a_fromObjPtr;
				return true;
			}

			currentType = currentType->parentTypeInfo;
		}

		// Second Pass: Find a matching object attached to the original object's handle
		VMHandle handle = a_fromObjPtr->GetHandle();
		if (handle == handlePolicy->EmptyHandle()) {
			return false;
		}

		bool objectFound = FindBoundObject(handle, a_toTypeInfoPtr->name.c_str(), a_toObjPtr);
		if (objectFound && a_toObjPtr != nullptr) {
			return true;
		}

		// Third pass: Create a new object for the handle
		VMTypeID typeId { 0 };
		if (GetTypeIDForScriptObject(a_toTypeInfoPtr->name, typeId) && handlePolicy->HandleIsType(typeId, handle)) {
			bool created = CreateObjectWithoutProperties(a_toTypeInfoPtr->name, a_toObjPtr);
			if (created && a_toObjPtr != nullptr) {
				objectBindPolicy->BindObject(a_toObjPtr, handle);
				return true;
			}
		}

		return false;
	}

	bool VirtualMachine::SetPropertyValue(BSTSmartPointer<Object>& a_obj, const char* a_propertyName, Variable& a_setVal)
	{
		BREADCRUMB()
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		if (a_obj == nullptr) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, R"(Cannot set property "%s" on a None object.)", a_propertyName);
			return false;
		}

		BSTSmartPointer<ObjectTypeInfo> owningType = nullptr;
		PropertyTypeInfo                propertyInfo {};

		if (!GetPropertyInfo(a_obj->type, a_propertyName, owningType, propertyInfo)) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "%s does not have a property named %s.", a_obj->type->GetName(), a_propertyName);
			return false;
		}

		if (propertyInfo.permissions == PropertyTypeInfo::Permissions::kReadOnly) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Property %s on object %s is read-only, cannot set a value.", a_propertyName, a_obj->type->GetName());
			return false;
		}

		Variable valueToSet = a_setVal;

		if (a_setVal.GetType() != propertyInfo.type) {
			bool coerced = false;

			if (propertyInfo.type.IsObject() && a_setVal.GetType().IsObject()) {
				BSTSmartPointer targetType((propertyInfo.type.GetTypeInfo()));
				BSTSmartPointer<Object>         castedObject = nullptr;

				if (CastObject(a_setVal.GetObject(), targetType, castedObject)) {
					valueToSet.SetObject(castedObject, targetType->GetRawType());  // AssignObjectWithType
					coerced = true;
				}
			}

			if (!coerced) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kError, "The type of property %s on object %s does not match the passed-in type.", a_propertyName, a_obj->type->GetName());
				return false;
			}
		}

		struct OneArg : IFunctionArguments
		{
			explicit OneArg(Variable& a_var) : IFunctionArguments(), setValue(a_var) {}
			bool operator()(BSScrapArray<Variable>& a_dst) const override
			{
				a_dst.resize(1);
				a_dst[0] = setValue;
				return true;
			}
			Variable setValue = valueToSet;
		};
		auto args = OneArg(valueToSet);
		BSTSmartPointer<IStackCallbackFunctor> noCallback = nullptr;
		const BSFixedString                 propertyName(a_propertyName ? a_propertyName : "");

		return CALL(REL::VariantID(98157, 104881, 0x1284fb0).offset(), bool, VirtualMachine*, int, BSTSmartPointer<Object>&, const BSFixedString&, IFunctionArguments*, BSTSmartPointer<IStackCallbackFunctor>&)(
			this, 0, a_obj, propertyName, &args, noCallback);  // sub_1412654e0
	}

	bool VirtualMachine::GetPropertyValue(BSTSmartPointer<Object>& a_obj, const char* a_propertyName, BSTSmartPointer<IStackCallbackFunctor>& a_callback)
	{
		BREADCRUMB()
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		if (a_obj == nullptr) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, R"(Cannot get property "%s" on a None object.)", a_propertyName);
			return false;
		}

		BSTSmartPointer<ObjectTypeInfo> owningType = nullptr;
		PropertyTypeInfo                propertyInfo {};

		if (!GetPropertyInfo(a_obj->type, a_propertyName, owningType, propertyInfo)) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "%s does not have a property named %s.", a_obj->type->GetName(), a_propertyName);
			return false;
		}

		if (propertyInfo.permissions == PropertyTypeInfo::Permissions::kWriteOnly) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Property %s on object %s is write-only, cannot obtain a value.", a_propertyName, a_obj->type->GetName());
			return false;
		}

		const BSFixedString propertyName(a_propertyName ? a_propertyName : "");
		ZeroFunctionArguments args;  // the engine's ZeroArguments

		return CALL(REL::VariantID(98157, 104881, 0x0).offset(), bool, VirtualMachine*, int, BSTSmartPointer<Object>&, const BSFixedString&, IFunctionArguments*, BSTSmartPointer<IStackCallbackFunctor>&)(
			this, 1, a_obj, propertyName, &args, a_callback);  // sub_1412654e0
	}

	bool VirtualMachine::GetVariableValue1(const BSTSmartPointer<Object>& a_obj, const std::uint32_t a_index, Variable& a_out) const
	{
		// Set to NONE
		a_out = Variable();

		if (a_obj != nullptr && a_obj->valid) {
			if (a_obj->type != nullptr && a_index < a_obj->type->GetTotalNumVariables()) {
				a_out = a_obj->variables[a_index];
				return true;
			}
		}

		return false;
	}

	bool VirtualMachine::GetVariableValue2(VMHandle a_handle, const BSFixedString& a_className, std::int32_t a_variableIndex, Variable& a_out) const
	{
		// Reset to NONE
		a_out = Variable();

		BSTSmartPointer<Object> object = nullptr;

		bool foundObject = FindBoundObject(a_handle, a_className.c_str(), object);

		if (foundObject && object != nullptr) {
			return GetVariableValue1(object, a_variableIndex, a_out);
		}

		return false;
	}

	void VirtualMachine::SendEvent(VMHandle a_handle, const BSFixedString& a_eventName, IFunctionArguments* a_args)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		BSScrapArray<BSTSmartPointer<Object>> targetObjects;
		{
			BSSpinLockGuard attachedScriptGuard(attachedScriptsLock);
			if (!attachedScripts.contains(a_handle)) {
				return;
			}

			for (const auto& object : attachedScripts.find(a_handle)->second) {
				targetObjects.push_back(BSTSmartPointer(object.get()));
			}
		}

		// callback is not used here
		BSTSmartPointer<IStackCallbackFunctor> callback = nullptr;
		for (auto& object : targetObjects) {
			DispatchMethodCall1(object, a_eventName, a_args, callback);
		}
	}

	void VirtualMachine::SendEventAll(const BSFixedString& a_eventName, IFunctionArguments* a_args)
	{
		BSSpinLockGuard guard(attachedScriptsLock);

		for (const auto& [handle, scripts] : attachedScripts) {
			SendEvent(handle, a_eventName, a_args);
		}
	}

	bool VirtualMachine::DispatchStaticCall(const BSFixedString& a_className, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		BREADCRUMB()
		BSTSmartPointer<ObjectTypeInfo> type = nullptr;
		if (!GetScriptObjectType1(a_className, type)) {
			return false;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		BSTSmartPointer<IFunction> method = nullptr;

		// NOTE: Skyrim does not check the lookup result or method not being nullptr.
		// This seems like a real oversight/bug, but keeping as-is to match Skyrim
		type->LookupStaticFunction(a_fnName, method, true);
		if (method->GetIsEmpty()) {
			// Method is empty/stub, call with None result
			if (a_result != nullptr) {
				a_result->operator()(Variable());
			}
			return true;
		}

		BSScrapArray<Variable> argsArray;

		bool argsCreated = a_args->operator()(argsArray);

		if (!argsCreated) {
			return false;
		}

		auto selfVar = Variable();
		auto query = BSTSmartPointer(new RawFuncCallQuery(IFuncCallQuery::CallType::kStatic, type, a_fnName, selfVar, argsArray));

		BSTSmartPointer<Stack> stack = nullptr;
		// CreateStack
		CreateStack(Stack::StackType::kNormal, a_result, stack);

		// QueueFunctionCall
		bool queued = stack != nullptr && QueueFunctionCall(stack, query);

		if (!queued) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Unable to call static function %s on object %s due to stack creation failure or queue full, call ignored.",
					a_fnName.c_str(), type->name.c_str());
			CleanupStack(stack);
			return false;
		}
		return true;
	}

	bool VirtualMachine::DispatchMethodCall1(BSTSmartPointer<Object>& a_obj, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		if (a_obj == nullptr) {
			return false;
		}

		const auto type = a_obj->type;

		BSTSmartPointer<ObjectTypeInfo> methodOwnerType = nullptr;
		BSTSmartPointer<IFunction> method = nullptr;

		bool methodFound = GetMemberMethod(type, a_fnName, a_obj->currentState, methodOwnerType, method);

		if (!methodFound || method == nullptr) {
			return false;
		}

		if (method->GetIsEmpty()) {
			// Method is empty/stub, call with None result
			if (a_result != nullptr) {
				a_result->operator()(Variable());
			}
			return true;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		BSScrapArray<Variable> argsArray;

		bool argsCreated = a_args->operator()(argsArray);

		if (!argsCreated) {
			return false;
		}

		Variable selfVar {};
		selfVar.SetObject(a_obj);
		auto query = BSTSmartPointer(new RawFuncCallQuery(IFuncCallQuery::CallType::kMember, type, a_fnName, selfVar, argsArray));

		BSTSmartPointer<Stack> stack = nullptr;
		// CreateStack
		CreateStack(Stack::StackType::kNormal, a_result, stack);

		// QueueFunctionCall
		bool queued = stack != nullptr && QueueFunctionCall(stack, query);

		if (!queued) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Unable to call member function %s on object %s due to stack creation failure or queue full, call ignored.",
					a_fnName.c_str(), type->name.c_str());
			CleanupStack(stack);
			return false;
		}
		return true;
	}

	bool VirtualMachine::DispatchMethodCall2(VMHandle a_handle, const BSFixedString& a_className, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		BSTSmartPointer<Object> boundObject = nullptr;
		bool found = FindBoundObject(a_handle, a_className.c_str(), boundObject);

		if (found && boundObject != nullptr) {
			return DispatchMethodCall1(boundObject, a_fnName, a_args, a_result);
		}
		return false;
	}

	// `BSTEventSink_TESTopicInfoEvent_::Handle_140929930` for SE 1.5.97 pulls this type somewhere from SkyrimScript::FragmentSystem
	// Needs reversing
	struct UnboundInfo
	{
		std::uint64_t unknown00;        // 0x00
		BSFixedString className;        // 0x08
		std::uint32_t unk10_00 : 3;   // 0x10 0-2
		std::uint32_t propertyCount: 29 ;   // 0x10 Unconfirmed 3-31, Skyrim simplify shifts away the first 3 bits
	};
	bool VirtualMachine::DispatchUnboundMethodCall(VMHandle a_handle, void* unk, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		BREADCRUMB()
		const auto unknownUnkType = *reinterpret_cast<UnboundInfo**>(unk);
		BREADCRUMB_WITH_DATA(unknownUnkType->className);
		if (!TypeCanBeBound(unknownUnkType->className, a_handle)) {
			return false;
		}

		BSTSmartPointer<Object> boundObject = nullptr;
		{
			BSSpinLockGuard guard(queuedUnbindLock);

			bool foundUnbind = false;
			for (auto& queuedUnbind : queuedUnbinds) {
				if (queuedUnbind.obj != nullptr && queuedUnbind.obj->GetHandle() == a_handle && queuedUnbind.obj->type->name == unknownUnkType->className) {
					foundUnbind = true;
					queuedUnbind.refCount++;
					boundObject = queuedUnbind.obj;
					break;
				}
			}
			if (!foundUnbind) {
				if (CreateObjectWithProperties(unknownUnkType->className, unknownUnkType->propertyCount, boundObject)) {
					BindObject(boundObject, a_handle, true);
					objectBindPolicy->Unk_0A(a_handle, boundObject, unk);
					TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk18);
					queuedUnbinds.push_back({.obj = boundObject, .refCount = 1});
				}
			}
		}

		if (boundObject == nullptr) {
			return false;
		}

		a_result->SetObject(boundObject);
		if (!DispatchMethodCall2(a_handle, unknownUnkType->className, a_fnName, a_args, a_result)) {
			UnbindObject(boundObject);
			return false;
		}

		return true;
	}

	bool VirtualMachine::IsWaitingOnLatent(VMStackID a_stackID) const
	{
		BSSpinLockGuard guard(runningStacksLock);
		return std::ranges::any_of(waitingLatentReturns, [a_stackID](const auto& pair) { return pair.first == a_stackID; });
	}

	void VirtualMachine::ReturnFromLatent(VMStackID a_stackID, const Variable& a_val)
	{
		BSSpinLockGuard guard(runningStacksLock);

		if (!allRunningStacks.contains(a_stackID)) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Received a latent return for stack %d, but stack is no longer running - ignoring.", a_stackID);
			return;
		}

		auto stack = allRunningStacks.find(a_stackID)->second;

		if (!waitingLatentReturns.contains(a_stackID)) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostError(errorLogger, stack, Severity::kError, "Received a latent return for stack %d, but stack is not waiting on a latent - ignoring.", a_stackID);
			return;
		}

		auto waitingStack = waitingLatentReturns.find(a_stackID)->second;
		waitingLatentReturns.erase(a_stackID);

		const auto topFrame = stack->top;
		const auto previousFrame = topFrame->previousFrame;

		if (previousFrame != nullptr) {
			// Note: We are assuming that `self` is always an object
			const auto topSelf = topFrame->self.GetObject();
			auto previousSelf = previousFrame->self.GetObject();

			if (topSelf != nullptr && previousSelf != nullptr && topSelf == previousSelf) {
				topFrame->self = Variable(); // NONE
			}
		}

		stack->state = Stack::State::kRunning;
		stack->returnValue = a_val;

		AttemptFunctionReturn(stack, true, false);
	}

	RE_COMPLETE ErrorLogger* VirtualMachine::GetErrorLogger() { return errorLogger; }
	RE_COMPLETE IObjectHandlePolicy* VirtualMachine::GetObjectHandlePolicy1() { return handlePolicy; }
	RE_COMPLETE IObjectHandlePolicy* VirtualMachine::GetObjectHandlePolicy2() const { return handlePolicy; }
	RE_COMPLETE ObjectBindPolicy* VirtualMachine::GetObjectBindPolicy1() { return objectBindPolicy; }
	RE_COMPLETE ObjectBindPolicy* VirtualMachine::GetObjectBindPolicy2() const { return objectBindPolicy; }
	RE_COMPLETE ISavePatcherInterface* VirtualMachine::GetSavePatcherInterface() { return savePatcherInterface; }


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

	RE_COMPLETE VMHandle VirtualMachine::GetBoundHandle(const BSTSmartPointer<Object>& a_objPtr) const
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

	void VirtualMachine::BindObject(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded)
	{
		if (a_objPtr == nullptr) {
			return;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);
		HandleLoadedBinding(a_objPtr, a_handle, a_diskLoaded);

		bool typeMatches = false;
		auto typeInfo = a_objPtr->type;
		if (typeInfo == nullptr) {
			a_objPtr->handleRef.ChangeHandle(handlePolicy->EmptyHandle());
			return;
		}

		while (typeInfo != nullptr) {
			if (VMTypeID typeId = 0; GetTypeIDForScriptObject(typeInfo->name, typeId)) {
				typeMatches = handlePolicy->HandleIsType(typeId, a_handle);
			}

			if (typeMatches) {
				break;
			}

			typeInfo = typeInfo->parentTypeInfo;
		}

		if (!typeMatches) {
			a_objPtr->handleRef.ChangeHandle(handlePolicy->EmptyHandle());
		}
	}

	void VirtualMachine::HandleLoadedBinding(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded)
	{
		if (a_objPtr == nullptr) {
			return;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);
		BSSpinLockGuard scriptLock(attachedScriptsLock);

		// First, erase object from existing VMHandle
		auto currentHandle = a_objPtr->GetHandle();
		if (attachedScripts.find(currentHandle) != attachedScripts.end()) {
			auto& currentScripts = attachedScripts.find(currentHandle)->second;
			for (auto& script : currentScripts) {
				if (script.get() == a_objPtr.get()) {
					currentScripts.erase(&script);
					break;
				}
			}
			if (currentScripts.empty()) {
				attachedScripts.erase(currentHandle);
			}
		}


		// Second, get or create the new VMHandle script array
		if (attachedScripts.find(a_handle) == attachedScripts.end()) {
			auto newScripts = BSTSmallSharedArray<AttachedScript>();
			attachedScripts.emplace(a_handle, newScripts);
		}

		// Third, push the new object and move handles
		auto& handleScripts = attachedScripts.find(a_handle)->second;

		const auto newScript = AttachedScript(a_objPtr, a_diskLoaded);
		handleScripts.push_back(newScript);

		a_objPtr->handleRef.ChangeHandle(a_handle);
	}

	void VirtualMachine::RemoveAllBoundObjects(const VMHandle a_handle)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);
		BSSpinLockGuard scriptGuard(attachedScriptsLock);
		const auto& scripts = attachedScripts.find(a_handle);
		if (scripts == attachedScripts.end()) {
			return;
		}

		for (auto& object : scripts->second) {
			object->ReleaseProperties();
		}

		attachedScripts.erase(a_handle);
	}

	void VirtualMachine::RemoveAllDiskLoadedBoundObjects(const VMHandle a_handle)
	{
		BSSpinLockGuard scriptGuard(attachedScriptsLock);
		const auto& scripts = attachedScripts.find(a_handle);
		if (scripts == attachedScripts.end()) {
			return;
		}

		auto& attachedScriptsArray = scripts->second;

		for (auto script = attachedScriptsArray.begin(); script != attachedScriptsArray.end();) {
			if (script->DiskLoaded()) {
				script->get()->ReleaseProperties();
				script = attachedScriptsArray.erase(script);
			} else {
				++script;
			}
		}

		if (attachedScriptsArray.empty()) {
			attachedScripts.erase(a_handle);
		}
	}

	void VirtualMachine::HandleCObjectDeletion(const VMHandle a_handle)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard scriptGuard(attachedScriptsLock);

		if (attachedScripts.find(a_handle) == attachedScripts.end()) {
			return;
		}

		const auto emptyHandle = handlePolicy->EmptyHandle();

		const auto& scripts = attachedScripts.find(a_handle)->second;
		for (auto& script : scripts) {
			// Someone still holding claim to this object, await cleanup
			if (script->handleRef.GetRef() > 1) {
				script.get()->handleRef.ChangeHandle(emptyHandle);
				objectsAwaitingCleanup.emplace_back(script.get());
			}
		}

		attachedScripts.erase(a_handle);
	}

	void VirtualMachine::UnbindObject(const BSTSmartPointer<Object>& a_objPtr)
	{
		BREADCRUMB()
		if (a_objPtr == nullptr) {
			return;
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk18);

		bool objectQueued = false;
		{
			BSSpinLockGuard guard(queuedUnbindLock);
			for (auto& unbind : queuedUnbinds) {
				if (unbind.obj == a_objPtr) {
					unbind.refCount--;
					if (unbind.refCount == 0) {
						queuedUnbinds.erase(&unbind);
					} else {
						objectQueued = true;
					}
					break;
				}
			}
		}

		if (objectQueued) {
			// Someone still has a claim to this object, do not free right away
			return;
		}

		const auto type = a_objPtr->type;
		{
			BSSpinLockGuard typeInfoGuard(typeInfoLock);
			if (!std::ranges::contains(typesToUnload, type)) {
				typesToUnload.push_back(type);
			}
		}

		const VMHandle emptyHandle = handlePolicy->EmptyHandle();
		const VMHandle objHandle = a_objPtr->GetHandle();
		if (objHandle == emptyHandle) {
			return;
		}

		BSSpinLockGuard scriptGuard(attachedScriptsLock);

		if (auto it = attachedScripts.find(objHandle); it != attachedScripts.end()) {
			auto& scripts = it->second;
			for (auto& script : scripts) {
				if (script.get() == a_objPtr.get()) {
					scripts.erase(&script);
					break;
				}
			}
			if (scripts.empty()) {
				attachedScripts.erase(objHandle);
			}
		}

		a_objPtr->handleRef.ChangeHandle(emptyHandle);
		objectsAwaitingCleanup.push_back(a_objPtr);
	}

	bool VirtualMachine::CreateObjectWithProperties(const BSFixedString& a_className, std::uint32_t a_numProperties, BSTSmartPointer<Object>& a_objPtr)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);

		a_objPtr = nullptr;

		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> type = nullptr;
		bool success = GetScriptObjectType1(a_className, type);

		if (!success) {
			return false;
		}

		a_objPtr = BSTSmartPointer(new (type->GetTotalNumVariables()) Object(type, handlePolicy, a_numProperties));
		objectBindPolicy->BindObject(a_objPtr, handlePolicy->EmptyHandle());
		a_objPtr->Initialize();

		return true;
	}

	bool VirtualMachine::InitObjectProperties(BSTSmartPointer<Object>& a_objPtr, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, bool a_arg3)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);

		if (a_objPtr == nullptr) {
			return false;
		}

		// We use source-level `ObjectTypeInfo` as temporary sub-class as part of source engine recreation, so we have to do an odd re-cast to compensate
		const auto type = BSTSmartPointer(reinterpret_cast<ObjectTypeInfo*>(a_objPtr->type.get()));

		auto self = Variable();
		self.SetObject(a_objPtr);

		for (const auto& [propertyName, initialValue] : a_propertyMap) {
			a_objPtr->remainingPropsToInit -= 1;
			BSTSmartPointer<ObjectTypeInfo> targetTypeinfo = nullptr;
			PropertyTypeInfo propertyTypeInfo {};

			// Copy in case the initial value has to be casted/coerced into the property's type
			Variable initialPropertyValue = initialValue;

			if (!GetPropertyInfo(type, propertyName.c_str(), targetTypeinfo, propertyTypeInfo)) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "%s does not have a property named %s, property skipped", type->GetName(), propertyName.c_str());
				continue;
			}

			if (propertyTypeInfo.permissions == PropertyTypeInfo::Permissions::kReadOnly) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "Property %s on object %s is read-only, property skipped", propertyName.c_str(), type->GetName());
				continue;
			}

			bool typesCompatible = true;

			// Type check similar to other type checks in different vfuncs:
			/*
			 * Identical Types -> Always true
			 * Literals (floats, bools, etc.) -> Not compatible (although casting will coerce it, not the case here)
			 * Objects -> Determined by `CastObject` if castable
			 * Arrays -> Always false, different arrays can't be casted/coerced as typical in other lanugages (mainly JVM)
			 */
			if (propertyTypeInfo.type != initialPropertyValue.GetType()) {
				bool isPropertyTypeObject = propertyTypeInfo.type.IsObject();
				bool isInitialValueObject = initialPropertyValue.IsObject();
				if (!isPropertyTypeObject || !isInitialValueObject) {
					typesCompatible = false;
				} else {
					// Attempt cast
					BSTSmartPointer<Object> castResult = nullptr;
					auto propertyType = BSTSmartPointer(propertyTypeInfo.type.GetTypeInfo());
					const bool castable = CastObject(initialPropertyValue.GetObject(), propertyType, castResult);
					if (castable) {
						initialPropertyValue.SetObject(castResult, propertyType->GetRawType());
					}
					typesCompatible = castable;
				}
			}

			if (!typesCompatible) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "The type of property %s on object %s does not match the passed-in type at creation, property skipped.", propertyName.c_str(), type->GetName());
				continue;
			}

			if (propertyTypeInfo.autoVarIndex == -1) {
				BSScrapArray<Variable> setterArgs;
				setterArgs.push_back(initialPropertyValue);
				auto query = BSTSmartPointer(new RawFuncCallQuery(IFuncCallQuery::CallType::kSetter, type, propertyName, self, setterArgs));

				BSTSmartPointer<IStackCallbackFunctor> noCallback = nullptr;
				BSTSmartPointer<Stack> stack;
				CreateStack(Stack::StackType::kPropertyInitialize, noCallback, stack);

				bool queued = stack != nullptr && QueueFunctionCall(stack, query);

				if (!queued) {
					FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Unable to call the setter for property %s on object %s due to stack creation failure or queue full, property skipped.",
					propertyName.c_str(), type->name.c_str());
					CleanupStack(stack);
				} else {
					// Call succeeded, but prop still pending initialization
					a_objPtr->remainingPropsToInit += 1;
				}
			} else {
				if (!a_objPtr->valid) {
					FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Cannot set property %s on object %s because the object is flagged as invalid, property skipped.",
					propertyName.c_str(), type->name.c_str());
				} else {
					a_objPtr->variables[propertyTypeInfo.autoVarIndex] = initialPropertyValue;
				}
			}
		}

		if (a_arg3) {
			a_objPtr->remainingPropsToInit -= 1;
		}

		if (a_objPtr->remainingPropsToInit == 0) {
			DispatchObjectInit(a_objPtr);
		}

		return true;
	}

	// sub_141251a50 - writes the string count, then every registered string in registration order
	bool WriteWritableStringTable(const WritableStringTable* a_table, SaveStorageWrapper* a_storage)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		bool       ok = true;
		const auto count = a_table->stringArray->count;
		if (a_table->indexSize == StringIndexSize::kSmall) {
			ok = a_storage->WriteValue(static_cast<std::uint16_t>(count)) == ErrorCode::kSuccess;
		} else if (a_table->indexSize == StringIndexSize::kLarge) {
			ok = a_storage->WriteValue(count) == ErrorCode::kSuccess;
		}

		// inlined begin()/end() of the chunked queue
		const StringChunk*   chunk = a_table->stringArray->firstChunk;
		const BSFixedString* cursor = a_table->stringArray->readPos;
		const BSFixedString* end = a_table->stringArray->writePos;
		if (const auto* last = a_table->stringArray->lastChunk; last && end >= reinterpret_cast<const BSFixedString*>(&last->next)) {
			if (last->next) {
				end = reinterpret_cast<const BSFixedString*>(last->next);
			}
		}

		while (ok && cursor != end) {
			ok = a_storage->WriteString(cursor->c_str(), true) == ErrorCode::kSuccess;
			++cursor;
			if (cursor >= chunk->strings + std::size(chunk->strings)) {
				chunk = chunk->next;
				if (chunk) {
					cursor = chunk->strings;
				}
			}
		}
		return ok;
	}

	// the closure state sub_141254d70 receives, layout must match the original
	struct WriteContext
	{
		BSStorage*            storage;      // 00
		WritableStringTable*  stringTable;  // 08
		bool                  ok;           // 10
		std::int32_t         unk;        // 14
	};
	static_assert(sizeof(WriteContext) == 0x18);

	// sub_141254f50
	static bool WriteVariableInfo(WriteContext* a_context, const BSFixedString& a_name, const TypeInfo& a_type)
	{
		++a_context->unk;
		a_context->ok = a_context->ok && a_context->stringTable->WriteStringIndex(a_context->storage, a_name);

		BSFixedString displayName("");
		FormatTypeName(a_type, displayName);  // TypeInfo::GetDisplayName_141253750
		a_context->ok = a_context->ok && a_context->stringTable->WriteStringIndex(a_context->storage, displayName);
		return a_context->ok;
	}

	// sub_141254d70 - writes one type: name index, parent name index ("" when there is none), variable count, then the variables
	static bool WriteTypeTableEntry(WriteContext* a_context, const BSFixedString* a_name, BSTSmartPointer<ObjectTypeInfo>* a_type)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		a_context->unk = 0;

		const auto writeStringIndex = [a_context](const BSFixedString& a_string) {
			return a_context->stringTable->WriteStringIndex(a_context->storage, a_string);
		};

		ObjectTypeInfo*                 type = a_type->get();
		const BSTSmartPointer<ObjectTypeInfo> parent = type->parentTypeInfo;  // keeps the parent alive while it is written

		a_context->ok = a_context->ok && writeStringIndex(*a_name);
		a_context->ok = a_context->ok && writeStringIndex(parent ? parent->name : BSFixedString(""));  // QEmptyString

		if (type->linkedValid != ObjectTypeInfo::LinkValidState::kLinkedValid) {
			a_context->ok = a_context->ok && a_context->storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess;
		} else {
			const std::uint32_t variableCount = type->variableCount;
			a_context->ok = a_context->ok && a_context->storage->WriteValue(variableCount) == ErrorCode::kSuccess;
			if (a_context->ok) {
				type->ForEachVariable(ObjectTypeInfo::WalkerMode::SelfOnly, [a_context](const BSFixedString& a_name, const TypeInfo& a_type) {
					return WriteVariableInfo(a_context, a_name, a_type);
				});
				// CALL(0x1254180, void, ObjectTypeInfo*, WriteContext*, std::uint32_t)(type, a_context, 1);  // sub_141254180 - the callback increments a_context->unk per variable written
			}
			// original quirk: this overwrites ok, so a failure above is masked when the type has no variables
			a_context->ok = a_context->unk == static_cast<std::int32_t>(variableCount);
		}
		return a_context->ok;
	}

	// sub_141253280 - writes the number of types, then each type through the per-entry writer
	static bool WriteTypeTable(BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>** a_table, BSStorage* a_storage, IVMSaveLoadInterface* a_saveInterface)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		auto* map = *a_table;
		if (!map) {
			return false;
		}

		if (a_storage->WriteValue(map->size()) != ErrorCode::kSuccess) {
			return false;
		}

		WriteContext context{ a_storage, a_saveInterface->GetWritableStringTable(), true, 0 };
		for (auto& [name, type] : *map) {
			if (!WriteTypeTableEntry(&context, &name, &type)) {  // sub_141254d70
				break;
			}
		}
		return context.ok;
	}

	// sub_14126b510 body - writes one ArrayInfo record: save id, element kind, element class name (object arrays only), length
	bool VirtualMachine::WriteArrayInfo(SaveStorageWrapper* a_wrapper, Array* a_array)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		BSFixedString className("");
		std::uint64_t id = 0;
		std::uint8_t  kind = 0;
		std::uint32_t length = 0;
		if (a_array) {
			id = GetArraySaveID(a_array);
			const auto& elementType = a_array->type_info();
			kind = static_cast<std::uint8_t>(elementType.GetUnmangledRawType());
			if (elementType.IsObject()) {
				className = elementType.GetTypeInfo()->name;
			}
			length = a_array->size();
		}

		bool ok = a_wrapper->WriteValue(id) == ErrorCode::kSuccess && a_wrapper->WriteValue(kind) == ErrorCode::kSuccess;
		if (kind == 1) {
			ok = ok && GetWritableStringTable()->WriteStringIndex(a_wrapper, className);
		}
		ok = ok && a_wrapper->WriteValue(length) == ErrorCode::kSuccess;

		if (!ok) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write array table entry for array 0x%X to save game", static_cast<unsigned>(id));
			FormatAndPostMessage(message, Severity::kError);
		}
		return ok;
	}

	// sub_141267620 - section 3, part 2: the array table (count, then one record per array)
	bool VirtualMachine::WriteArrayTable(SaveStorageWrapper* a_wrapper)
	{
		const auto fail = [this] {
			FormatAndPostMessage("Unable to write array table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(arrayCount) != BSStorageDefs::ErrorCode::kSuccess) {  // inlined Write<u32>
			return fail();
		}

		for (auto& array : arrays) {
			if (!WriteArrayInfo(a_wrapper, array.get())) {
				return fail();
			}
		}
		return true;
	}

	// sub_141267cc0 + sub_141270960 - section 3, part 3: the stack table (next stack id, count, then [stack id][waiting on latent] per running stack)
	bool VirtualMachine::WriteStackTable(SaveStorageWrapper* a_wrapper)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const auto fail = [this] {
			FormatAndPostMessage("Unable to write stack table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(nextStackID) != ErrorCode::kSuccess) {  // inlined Write<u32>
			return fail();
		}
		if (a_wrapper->WriteValue(allRunningStacks.size()) != ErrorCode::kSuccess) {  // sub_1402a5010
			return fail();
		}

		for (const auto& [stackID, stack] : allRunningStacks) {
			bool ok = a_wrapper->WriteValue(stackID) == ErrorCode::kSuccess;  // the id (u32)
			ok = ok && a_wrapper->WriteValue(static_cast<std::uint8_t>(IsWaitingOnLatent(stackID) ? 1 : 0)) == ErrorCode::kSuccess;
			if (!ok) {
				TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

				char message[0x400];
				std::snprintf(message, sizeof(message), "Failed to write stack table entry for stack %u to save game", static_cast<unsigned>(stackID));
				FormatAndPostMessage(message, Severity::kError);
				return fail();  // the original posts the entry message, then the table message
			}
		}
		return true;
	}


	// closure state of sub_141277a40, layout must match until that function is ported
	struct ObjectWriteContext
	{
		BSStorage*            storage;        // 00
		IObjectHandlePolicy*  handlePolicy;   // 08
		IVMSaveLoadInterface* saveInterface;  // 10
		VirtualMachine*       vm;             // 18
		VMHandle              handle;         // 20
		bool                  ok;             // 28
	};
	static_assert(sizeof(ObjectWriteContext) == 0x30);

	// sub_141233b70 - writes the body of a null object: zero flag, the empty state name, three zero u32 fields
	static bool WriteNullObjectBody(BSStorage* a_storage, IVMSaveLoadInterface* a_saveInterface)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		return a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess &&
			  a_saveInterface->GetWritableStringTable()->WriteStringIndex(a_storage, BSFixedString("")) &&  // QEmptyString_14019A900, the interned empty string
			   a_storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess &&
			   a_storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess &&
			   a_storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess;
	}

	// sub_141236190 - writes a Variable: a kind byte, then the value by kind
	static bool WriteVariable(const Variable& a_variable, BSStorage* a_storage, IVMSaveLoadInterface* a_saveInterface)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		using RawType = TypeInfo::RawType;

		const auto type = a_variable.GetType();
		const auto kind = type.GetUnmangledRawType();

		bool ok = a_storage->WriteValue(static_cast<std::uint8_t>(kind)) == ErrorCode::kSuccess;
		auto* stringTable = a_saveInterface->GetWritableStringTable();

		switch (kind) {
		case RawType::kObject:
			{
				// the class name; a plain kObject (raw value 1, no class) fails like the original
				if (type.GetRawType() < RawType::kArraysEnd) {
					ok = false;
				} else {
					ok = ok && stringTable->WriteStringIndex(a_storage, type.GetTypeInfo()->name);
				}

				const BSTSmartPointer<Object> object = a_variable.GetObject();  // the reference keeps it alive across the write
				const std::uint64_t           id = object ? a_saveInterface->GetObjectSaveID(object.get()) : 0;
				return ok && a_storage->WriteValue(id) == ErrorCode::kSuccess;
			}
		case RawType::kString:
			return ok && stringTable->WriteStringIndex(a_storage, a_variable.GetString());
		case RawType::kObjectArray:
		case RawType::kStringArray:
		case RawType::kIntArray:
		case RawType::kFloatArray:
		case RawType::kBoolArray:
			{
				if (kind == RawType::kObjectArray) {
					// a class array carries its element class; a literal kObjectArray without a class would read a junk pointer in the original
					if (type.GetRawType() < RawType::kArraysEnd) {
						ok = false;
					} else {
						ok = ok && stringTable->WriteStringIndex(a_storage, type.GetTypeInfo()->name);
					}
				}

				const BSTSmartPointer<Array> array = a_variable.GetArray();
				const std::uint64_t          id = array ? a_saveInterface->GetArraySaveID(array.get()) : 0;
				return ok && a_storage->WriteValue(id) == ErrorCode::kSuccess;
			}
		case RawType::kInt:
			return ok && a_storage->WriteValue(a_variable.GetSInt()) == ErrorCode::kSuccess;
		case RawType::kFloat:
			return ok && a_storage->WriteValue(std::bit_cast<std::uint32_t>(a_variable.GetFloat())) == ErrorCode::kSuccess;
		case RawType::kBool:
			return ok && a_storage->WriteValue(static_cast<std::uint32_t>(a_variable.GetBool())) == ErrorCode::kSuccess;
		default:  // None and the unused NoneArray: the four value bytes, zero
			return ok && a_storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess;
		}
	}
	// sub_141233830 - writes the object body: flags, state name, remaining property count, the owning stack id (when locked), then the member variables
	static bool WriteObjectBody(Object* a_object, BSStorage* a_storage, IVMSaveLoadInterface* a_saveInterface, VirtualMachine* a_vm)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const auto   owningStack = a_object->GetOwningStack();
		std::uint8_t flags = 0;
		if (a_object->constructed) flags |= 0x01;
		if (a_object->valid) flags |= 0x02;
		if (owningStack) flags |= 0x04;
		if (a_object->initialized) flags |= 0x08;
		if (a_object->IsPendingReset()) flags |= 0x10;

		const auto handleName = [&a_object] {
			BSFixedString name;
			Object::ObjectHandleRef::GetHandlePolicy()->ConvertHandleToString(a_object->handleRef._handle, name);
			return name;
		};

		bool ok = a_storage->WriteValue(flags) == ErrorCode::kSuccess &&
		          a_saveInterface->GetWritableStringTable()->WriteStringIndex(a_storage, a_object->currentState) &&
		          a_storage->WriteValue(a_object->remainingPropsToInit) == ErrorCode::kSuccess;
		if (owningStack) {
			ok = ok && a_storage->WriteValue(owningStack->stackID) == ErrorCode::kSuccess;
		}

		if (!ok) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write basic script data for %s attached to %s", a_object->type->name.c_str(), handleName().c_str());
			a_vm->FormatAndPostMessage(message, ErrorLogger::Severity::kError);
			return false;
		}

		if (!a_object->constructed) {
			return a_storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess;
		}

		const std::uint32_t count = a_object->type->GetTotalNumVariables();
		if (a_storage->WriteValue(count) != ErrorCode::kSuccess) {
			return false;  // no message in the original
		}

		for (std::uint32_t i = 0; i < count; ++i) {
			if (!WriteVariable(a_object->variables[i], a_storage, a_saveInterface) /*CALL(0x1236190, bool, Variable*, BSStorage*, IVMSaveLoadInterface*)(&a_object->variables[i], a_storage, a_saveInterface)*/) {  // sub_141236190
				ObjectTypeInfo::VariableInfo variable;
				variable.name = "<unknown variable>";
				a_object->type->LookupMemberVariable(variable, i);  // GetMemberVariableNameByIndex_141238320

				char message[0x400];
				std::snprintf(message, sizeof(message), "Failed to write variable %s on script %s attached to %s to save game",
					variable.name.c_str(), a_object->type->name.c_str(), handleName().c_str());
				a_vm->FormatAndPostMessage(message, ErrorLogger::Severity::kError);
				return false;
			}
		}
		return true;
	}

	// sub_141277a40 - writes one object record: its save id, then its body; a null object gets the null record
	static void WriteObject(ObjectWriteContext* a_context, Object* a_object)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		if (!a_object) {
			bool ok = a_context->ok && a_context->storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess;
			ok = ok && WriteNullObjectBody(a_context->storage, a_context->saveInterface); // CALL(0x1233B70, bool, BSStorage*, IVMSaveLoadInterface*)(a_context->storage, a_context->saveInterface);  // sub_141233b70
			a_context->ok = ok;
			a_context->vm->FormatAndPostMessage(
				ok ? "Null object written to save game" : "Failed to write Null object to save game",
				ok ? ErrorLogger::Severity::kWarning : ErrorLogger::Severity::kError);
			return;
		}

		const std::uint64_t id = a_context->saveInterface->GetObjectSaveID(a_object);
		bool ok = a_context->ok && a_context->storage->WriteValue(id) == ErrorCode::kSuccess;  // sub_140c38a90
		ok = ok && WriteObjectBody(a_object, a_context->storage, a_context->saveInterface, a_context->vm); // CALL(0x1233830, bool, Object*, BSStorage*, IVMSaveLoadInterface*, VirtualMachine*)(a_object, a_context->storage, a_context->saveInterface, a_context->vm);  // sub_141233830, the object body
		a_context->ok = ok;

		if (!ok) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

			BSFixedString typeName("<unknown>");
			if (const BSTSmartPointer<ObjectTypeInfo> type = a_object->type) {
				typeName = type->name;
			}
			BSFixedString handleName;
			a_context->handlePolicy->ConvertHandleToString(a_context->handle, handleName);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write script %s attached to %s to save game", typeName.c_str(), handleName.c_str());
			a_context->vm->FormatAndPostMessage(message, ErrorLogger::Severity::kError);
		}
	}

	// sub_141268570 - section 3, part 4: object data (variables) of every attached script, then of every detached object
	bool VirtualMachine::WriteObjects(SaveStorageWrapper* a_wrapper)
	{
		const auto fail = [this] {
			FormatAndPostMessage("Unable to write objects to save game", Severity::kError);
			return false;
		};

		bool ok = true;
		for (auto& [handle, scripts] : attachedScripts) {
			ObjectWriteContext context{ a_wrapper, handlePolicy, this, this, handle, true };
			for (auto& script : scripts) {
				WriteObject(&context, script.get()); // CALL(0x1277A40, void, ObjectWriteContext*, Object*)(&context, script.get());  // sub_141277a40, get() strips the flag bit
				if (!context.ok) {
					break;
				}
			}

			ok = ok && context.ok;
			if (!ok) {
				break;
			}
		}
		if (!ok) {
			return fail();
		}

		ObjectWriteContext detachedContext{ a_wrapper, handlePolicy, this, this, handlePolicy->EmptyHandle(), true };
		for (auto& object : objectsAwaitingCleanup) {
			WriteObject(&detachedContext, object.get()); // CALL(0x1277A40, void, ObjectWriteContext*, Object*)(&detachedContext, object.get());
			if (!detachedContext.ok) {
				return fail();
			}
		}
		return true;
	}

	// sub_14126b8b0 body - writes one array record: save id then body; a null array gets the null record
	// sub_14126b8b0 body + sub_141242130 - writes one array record: save id then its elements; a null array gets the null record
	bool VirtualMachine::WriteArray(SaveStorageWrapper* a_wrapper, Array* a_array)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		if (!a_array) {
			const bool ok = a_wrapper->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess;  // sub_141242200 is just `return 1`, a null array has no body
			FormatAndPostMessage(
				ok ? "Null array written to save game" : "Failed to write Null array to save game",
				ok ? Severity::kWarning : Severity::kError);
			return ok;
		}

		const std::uint64_t id = GetArraySaveID(a_array);
		bool                ok = a_wrapper->WriteValue(id) == ErrorCode::kSuccess;

		// Array::Save_141242130
		for (std::uint32_t i = 0; ok && i < a_array->size(); ++i) {
			if (!WriteVariable((*a_array)[i], a_wrapper, this)) {
				char message[0x400];
				std::snprintf(message, sizeof(message), "Failed to write element %u on array 0x%X to save game", i, static_cast<unsigned>(id));
				FormatAndPostMessage(message, Severity::kError);
				ok = false;
			}
		}

		if (!ok) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write array 0x%08X to save game", static_cast<unsigned>(id));
			FormatAndPostMessage(message, Severity::kError);
		}
		return ok;
	}

	// sub_141268a70 - section 3, part 5: the element data of every array
	bool VirtualMachine::WriteArrays(SaveStorageWrapper* a_wrapper)
	{
		for (auto& array : arrays) {
			if (!WriteArray(a_wrapper, array.get())) {
				FormatAndPostMessage("Unable to write arrays to save game", Severity::kError);
				return false;
			}
		}
		return true;
	}

	// sub_141280b70 - replaces the local/member variable index operands with identifier names, the inverse of LinkerProcessor::ResolveVariableReferences
	static void ResolveVariableNames(UnlinkedTypes::InstructionStream* stream, const Internal::VDescTable& a_descTable, const BSScrapArray<BSFixedString>* a_memberVariableNames,
		ErrorLogger* a_logger, const BSFixedString& a_objectTypeName, const BSFixedString& a_functionName)
	{
		using Type = ByteCode::Argument::Type;

		for (auto* node = stream->instructionListHead; node != nullptr; node = node->next) {
			for (std::uint32_t i = 0; i < node->argCount; ++i) {
				auto& argument = node->args[i];

				if (argument.GetType() == Type::kMemberVarIdx && a_memberVariableNames) {
					const auto index = argument.GetMemberVarIdx();
					bool       resolved = false;

					if (index == 0) {
						argument.SetIdentifier("self");  // data_1431D0C20
						resolved = true;
					} else if (index == 1) {
						argument.SetIdentifier("::State");  // data_1431D0C18
						resolved = true;
					} else if (index - 2 < a_memberVariableNames->size()) {
						const BSFixedString name = (*a_memberVariableNames)[index - 2];
						if (!name.empty()) {  // the original compares against the interned empty string
							argument.SetIdentifier(name);
							resolved = true;
						}
					}

					if (!resolved) {
						FormatAndPostErrorNoStack(a_logger, ErrorLogger::Severity::kError, "Failed to find member variable %u used in %s.%s()", index, a_objectTypeName.c_str(), a_functionName.c_str());
					}
				} else if (argument.GetType() == Type::kLocalVarIdx) {
					const auto index = argument.GetLocalVarIdx();
					if (index >= a_descTable.totalEntries) {
						FormatAndPostErrorNoStack(a_logger, ErrorLogger::Severity::kError, "Failed to find local variable %u used in %s.%s()", index, a_objectTypeName.c_str(), a_functionName.c_str());
					} else {
						argument.SetIdentifier(a_descTable.entries[index].first);
					}
				}
			}
		}
	}

	// sub_1412830b0 - fills an UnlinkedTypes::Function from a loaded IFunction (header, params, locals, decompiled instruction stream)
	static void BuildUnlinkedFunction(UnlinkedTypes::Function& a_out, BSTSmartPointer<IFunction>* a_function,
		BSScrapArray<BSFixedString>* a_memberVariableNames, ErrorLogger* a_logger)
	{
		// Reset unlinked function
		a_out = {};

		auto* function = a_function->get();
		if (!function) {
			return;
		}

		// original wraps the string stores in a TLS[0x768] = 0x17 scope (allocation category?), omitted
		{
			BSFixedString returnTypeName("");
			FormatTypeName(function->GetReturnType(), returnTypeName);  // TypeInfo::GetDisplayName_141253750
			a_out.returnTypeName = returnTypeName;
		}
		a_out.docString = function->GetDocString();
		a_out.isNative = function->GetIsNative();
		a_out.isGlobal = function->GetIsStatic();
		a_out.functionType = function->GetFunctionType();
		a_out.userFlags = function->GetUserFlags();

		a_out.paramNameArray.resize(function->GetParamCount());
		a_out.paramTypeArray.resize(function->GetParamCount());
		for (std::uint32_t i = 0; i < a_out.paramNameArray.size(); ++i) {
			BSFixedString name("");
			TypeInfo      type;
			function->GetParam(i, name, type);

			BSFixedString typeName("");
			FormatTypeName(type, typeName);
			a_out.paramNameArray[i] = name;
			a_out.paramTypeArray[i] = typeName;
		}

		if (a_out.isNative) {
			a_out.localNameArray.clear();
			a_out.localTypeArray.clear();
			return;
		}

		auto* scriptFunction = static_cast<Internal::ScriptFunction*>(function);  // the HLIL reads ScriptFunction fields directly
		auto& descTable = scriptFunction->descTable;

		a_out.localNameArray.resize(descTable.totalEntries - descTable.paramCount);
		a_out.localTypeArray.resize(descTable.totalEntries - descTable.paramCount);
		for (std::uint32_t i = 0; i < a_out.localNameArray.size(); ++i) {
			const std::uint32_t index = descTable.paramCount + i;
			// original: index >= totalEntries -> EmptyDescTableEntry_141247c50 (unreachable here)
			const auto& entry = descTable.entries[index];

			BSFixedString typeName("");
			FormatTypeName(entry.second, typeName);
			a_out.localNameArray[i] = entry.first;
			a_out.localTypeArray[i] = typeName;
		}

		const auto instructionCount = scriptFunction->instructions.GetInstructionNumberForOffset(scriptFunction->instructions.numInstructionBits);

		UnlinkedTypes::InstructionStream stream(instructionCount);  // InstructionStream::InstructionStream(unsigned int)_141280330
		stream.UnpackFrom(scriptFunction->instructions); // CALL(0x12815D0, void, UnlinkedTypes::InstructionStream*, RE::BSScript::ByteCode::PackedInstructionStream*)(&stream, &scriptFunction->instructions);  // sub_1412815d0
		ResolveVariableNames(&stream, descTable, a_memberVariableNames, a_logger, function->GetObjectTypeName(), function->GetName()); // CALL(0x1280B70, void, UnlinkedTypes::InstructionStream*, Internal::VDescTable*, BSScrapArray<BSFixedString>*, ErrorLogger*, const BSFixedString*, const BSFixedString*)(&stream, &descTable, a_memberVariableNames, a_logger, &function->GetObjectTypeName(), &function->GetName());  // sub_141280b70 - the decompile

		a_out.instructionStream = std::move(stream);
		// stream now holds the output's previous contents (empty after the reset) and is destroyed here, ~InstructionStream_141280500
	}

	// sub_1412381b0 - the type's member variable names in slot order (ancestors first)
	static void GetMemberVariableNames(ObjectTypeInfo* a_type, BSScrapArray<BSFixedString>& a_out)
	{
		// first pass sizes the array: the walk visits exactly the kLinkedValid chain the original sums variableCount over
		std::uint32_t total = 0;
		a_type->ForEachVariable(ObjectTypeInfo::WalkerMode::ParentsFirst, [&total](const BSFixedString&, const TypeInfo&) {
			++total;
			return true;
		});

		a_out.clear();  // original replaces *out (its old contents end up in the destroyed local)
		a_out.reserve(total);
		a_type->ForEachVariable(ObjectTypeInfo::WalkerMode::ParentsFirst, [&a_out](const BSFixedString& a_name, const TypeInfo&) {
			a_out.push_back(a_name);  // sub_140AFA330
			return true;
		});
	}

	// sub_1412476a0 - builds the UnlinkedTypes::Function description of a frame's function
	static bool GetUnlinkedFunction(BSTSmartPointer<IFunction>* a_function, BSTSmartPointer<ObjectTypeInfo>* a_frameType, VirtualMachine* a_vm, UnlinkedTypes::Function* a_out)
	{
		auto* function = a_function->get();

		if (function->GetIsStatic()) {
			BuildUnlinkedFunction(*a_out, a_function, nullptr, a_vm->GetErrorLogger()); // CALL(0x12830B0, Fn, UnlinkedTypes::Function*, BSTSmartPointer<IFunction>*, BSScrapArray<BSFixedString>*, ErrorLogger*)(a_out, a_function, nullptr, a_vm->GetErrorLogger());  // sub_1412830b0
			return true;
		}

		BSTSmartPointer<ObjectTypeInfo> current = *a_frameType;
		const BSFixedString             objectTypeName = function->GetObjectTypeName();  // copy

		while (current && current->name.c_str() != objectTypeName.c_str()) {
			current = current->parentTypeInfo;
		}

		if (!current) {
			return false;
		}

		BSScrapArray<BSFixedString> memberVariableNames;
		GetMemberVariableNames(current.get(), memberVariableNames);
		BuildUnlinkedFunction(*a_out, a_function, &memberVariableNames, a_vm->GetErrorLogger()); //CALL(0x12830B0, Fn, UnlinkedTypes::Function*, BSTSmartPointer<IFunction>*, BSScrapArray<BSFixedString>*, ErrorLogger*)(a_out, a_function, &memberVariableNames, a_vm->GetErrorLogger());  // sub_1412830b0
		return true;
	}

	// sub_141248990 - writes one instruction argument: a type byte, then the value for the types that carry one
	static bool WriteArgument(const ByteCode::Argument& a_arg, WritableStringTable* a_stringTable, BSStorage* a_storage)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		using Type = ByteCode::Argument::Type;

		const auto type = a_arg.GetType();
		if (a_storage->WriteValue(static_cast<std::uint8_t>(type)) != ErrorCode::kSuccess) {
			return false;
		}

		switch (type) {
		case Type::kNone:
			return true;
		case Type::kIdentifier:
		case Type::kString:  // 0x1251CB0 and 0x1251C50 are two copies of the same by-value thunk over 0x1251B80
			return a_stringTable->WriteStringIndex(a_storage, a_arg.GetString());
		case Type::kInt:
			return a_storage->WriteValue(a_arg.GetInt()) == ErrorCode::kSuccess;  // sub_1409359f0
		case Type::kFloat:
			return a_storage->WriteValue(a_arg.GetFloat()) == ErrorCode::kSuccess;  // sub_1409773c0
		case Type::kBool:
			return a_storage->WriteValue(static_cast<std::uint8_t>(a_arg.GetBool() ? 1 : 0)) == ErrorCode::kSuccess;  // sub_140935990
		default:  // kLocalVarIdx / kMemberVarIdx never survive ResolveVariableNames
			return false;
		}
	}

	// sub_141283a60 - writes an unlinked function: return type, docstring, flags, parameters, locals and instructions
	static bool WriteUnlinkedFunction(const UnlinkedTypes::Function& a_function, WritableStringTable* a_stringTable, BSStorage* a_storage)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		std::uint8_t flags = 0;
		if (a_function.isGlobal) {
			flags |= 1;
		}
		if (a_function.isNative) {
			flags |= 2;
		}

		// u16 count, then a (name, type) string index pair per entry
		const auto writePairs = [&](const BSScrapArray<BSFixedString>& a_names, const BSScrapArray<BSFixedString>& a_types) {
			if (a_storage->WriteValue(static_cast<std::uint16_t>(a_names.size())) != ErrorCode::kSuccess) {
				return false;
			}
			for (std::uint32_t i = 0; i < a_names.size(); ++i) {
				if (!a_stringTable->WriteStringIndex(a_storage, a_names[i]) ||
					!a_stringTable->WriteStringIndex(a_storage, a_types[i])) {
					return false;
					}
			}
			return true;
		};

		const bool ok = a_stringTable->WriteStringIndex(a_storage, a_function.returnTypeName) &&
						a_stringTable->WriteStringIndex(a_storage, a_function.docString) &&
						a_storage->WriteValue(a_function.userFlags) == ErrorCode::kSuccess &&
						a_storage->WriteValue(flags) == ErrorCode::kSuccess &&
						writePairs(a_function.paramNameArray, a_function.paramTypeArray);
		if (!ok) {
			return false;
		}

		if (a_function.isNative) {
			return a_storage->WriteValue(std::uint16_t{ 0 }) == ErrorCode::kSuccess &&  // locals
				   a_storage->WriteValue(std::uint16_t{ 0 }) == ErrorCode::kSuccess;    // opcodes
		}

		if (!writePairs(a_function.localNameArray, a_function.localTypeArray) ||
			a_storage->WriteValue(static_cast<std::uint16_t>(a_function.instructionStream.functionCodeSize)) != ErrorCode::kSuccess) {
			return false;
			}

		// UnlinkedTypes::(anon)::WriteInstructionsFunctor : InstructionStream::InstructionFunctor - {vtable, stringTable, storage, opCode, argIndex, info, ok}
		class WriteInstructionsFunctor : public UnlinkedTypes::InstructionStream::InstructionFunctor
		{
		public:
			WriteInstructionsFunctor(WritableStringTable* a_stringTable, BSStorage* a_storage) :
				stringTable(a_stringTable), storage(a_storage) {}
			~WriteInstructionsFunctor() override = default;

			bool VisitArgument(ByteCode::Argument& a_arg) override  // Func1_1412850a0
			{
				ok = ok && WriteArgument(a_arg, stringTable, storage);  // sub_141248990

				if (ok) {
					using OpCode = CodeTasklet::OpCode;

					// info is the total argument count, so the variable argument count is what remains after the fixed operands
					std::uint32_t fixedCount = 0;
					if (opCode == std::to_underlying(OpCode::kCALLMETHOD) || opCode == std::to_underlying(OpCode::kCALLSTATIC)) {
						fixedCount = 3;
					} else if (opCode == std::to_underlying(OpCode::kCALLPARENT)) {
						fixedCount = 2;
					}

					if (fixedCount != 0 && argIndex == fixedCount - 1) {
						ByteCode::Argument varArgCount;  // sub_1412480e0 builds this from info - fixedCount
						varArgCount.SetInt(static_cast<std::int32_t>(info - fixedCount));
						ok = WriteArgument(varArgCount, stringTable, storage);
					}
				}

				++argIndex;
				return ok;
			}

			bool VisitInstruction(std::uint32_t a_opCode, std::uint32_t a_info) override  // Func2_141284ff0
			{
				opCode = a_opCode;
				argIndex = 0;
				info = a_info;
				ok = ok && storage->WriteValue(static_cast<std::uint8_t>(a_opCode)) == BSStorageDefs::ErrorCode::kSuccess;
				return ok;
			}

			WritableStringTable* stringTable;   // 08
			BSStorage*           storage;       // 10
			std::uint32_t        opCode{ 0 };   // 18
			std::uint32_t        argIndex{ 0 }; // 1C
			std::uint32_t        info{ 0 };     // 20
			bool                 ok{ true };    // 24
		};

		WriteInstructionsFunctor functor(a_stringTable, a_storage);  // vfuncs unseen
		a_function.instructionStream.ForEachInstruction(functor);
		return functor.ok;
	}

	// sub_1412453e0 - writes the body of a null stack: zero version bytes, a None return value, zero flags, an empty callback record and no frames
	static bool WriteNullStackBody(BSStorage* a_storage, IVMSaveLoadInterface* a_saveInterface, IStackCallbackSaveInterface* a_callbackSaveInterface)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const bool ok = a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess &&
						a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess &&
						WriteVariable(Variable(), a_storage, a_saveInterface) &&
						a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess &&
						a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess;
		if (!ok) {
			return false;
		}

		BSTSmartPointer<IStackCallbackFunctor> noFunctor;
		return a_callbackSaveInterface->SaveCallback(a_storage, noFunctor) &&  // IStackCallbackSaveInterface slot 2
			   a_storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess;  // frame count
	}

	// sub_1412430c0 - writes one stack frame: variable count, flags, function identity, the unlinked function, the instruction ordinal, self and the frame variables
	static bool WriteStackFrame(StackFrame* a_frame, BSStorage* a_storage, IVMSaveLoadInterface* a_saveInterface, VirtualMachine* a_vm, VMStackID a_stackID, std::uint32_t a_index)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		auto*      function = a_frame->owningFunction.get();
		const bool isStatic = function->GetIsStatic();
		const auto functionType = function->GetFunctionType();
		auto*      stringTable = a_saveInterface->GetWritableStringTable();

		std::uint8_t flags = 0;
		if (isStatic) {
			flags |= 1;
		}
		if (a_frame->instructionsValid) {
			flags |= 2;
		}

		bool ok = a_storage->WriteValue(a_frame->size) == ErrorCode::kSuccess &&
		          a_storage->WriteValue(flags) == ErrorCode::kSuccess &&
		          a_storage->WriteValue(static_cast<std::uint8_t>(functionType)) == ErrorCode::kSuccess &&
		          stringTable->WriteStringIndex(a_storage, a_frame->owningObjectType->name) &&
		          stringTable->WriteStringIndex(a_storage, function->GetObjectTypeName()) &&
		          stringTable->WriteStringIndex(a_storage, function->GetName());

		if (ok && !isStatic && functionType == IFunction::FunctionType::kNormal) {
			ok = stringTable->WriteStringIndex(a_storage, function->GetStateName());
		}

		if (ok) {
			UnlinkedTypes::Function unlinked;  // original: Function_141246FB0 ctor, inlined dtor afterwards
			ok = GetUnlinkedFunction(&a_frame->owningFunction, &a_frame->owningObjectType, a_vm, &unlinked) &&
			     a_storage->WriteValue(std::uint8_t{ 3 }) == ErrorCode::kSuccess &&                                                   // opcode version major
			     	a_storage->WriteValue(std::uint8_t{ 2 }) == ErrorCode::kSuccess && // opcode version minor
			     		WriteUnlinkedFunction(unlinked, stringTable, a_storage); // CALL(0x1283A60, bool, UnlinkedTypes::Function*, WritableStringTable*, BSStorage*)(&unlinked, stringTable, a_storage);  // sub_141283a60, unseen
		}

		std::uint32_t instructionPointer = a_frame->instructionPointer;
		if (!function->GetIsNative()) {
			instructionPointer = static_cast<Internal::ScriptFunction*>(function)->instructions.GetInstructionNumberForOffset(instructionPointer);
		}

		ok = ok &&
		     a_storage->WriteValue(instructionPointer) == ErrorCode::kSuccess &&
		     WriteVariable(a_frame->self, a_storage, a_saveInterface);

		auto*               stack = a_frame->parent;
		const std::uint32_t pageHint = stack->GetPageForFrame(a_frame);
		for (std::uint32_t i = 0; ok && i < a_frame->size; ++i) {
			ok = WriteVariable(stack->GetStackFrameVariable(a_frame, i, pageHint), a_storage, a_saveInterface);
		}

		if (!ok) {
			char message[1024];
			std::snprintf(message, sizeof(message), "Failed to write stack frame %u in stack %u to save", a_index, static_cast<std::uint32_t>(a_stackID));
			a_vm->FormatAndPostMessage(message, IVirtualMachine::Severity::kError);
		}

		return ok;
	}

	// sub_1412786c0 - writes the tasklet's resume reason, the last byte of a stack body
	static bool WriteCodeTasklet(const RE::BSScript::Internal::CodeTasklet* a_tasklet, BSStorage* a_storage)
	{
		return a_storage->WriteValue(static_cast<std::uint8_t>(a_tasklet->resumeReason.get())) == BSStorageDefs::ErrorCode::kSuccess;
	}

	// sub_141244fc0 - writes a stack body: state, freeze state, return value, flags, type, next stack id, callback record, frames, tasklet
	static bool WriteStackBody(Stack* a_stack, BSStorage* a_storage, IVMSaveLoadInterface* a_saveInterface, VirtualMachine* a_vm, IStackCallbackSaveInterface* a_callbackSaveInterface)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		std::uint8_t flags = 0;
		if (a_stack->nextStack) {
			flags |= 1;
		}
		if (a_stack->owningTasklet) {
			flags |= 2;
		}

		const bool ok = a_storage->WriteValue(static_cast<std::uint8_t>(a_stack->state.get())) == ErrorCode::kSuccess &&
		                a_storage->WriteValue(static_cast<std::uint8_t>(a_stack->freezeState.get())) == ErrorCode::kSuccess &&
		                WriteVariable(a_stack->returnValue, a_storage, a_saveInterface) &&
		                a_storage->WriteValue(flags) == ErrorCode::kSuccess &&
		                a_storage->WriteValue(static_cast<std::uint8_t>(a_stack->stackType.get())) == ErrorCode::kSuccess;
		if (!ok) {
			return false;
		}

		if (a_stack->nextStack && a_storage->WriteValue(a_stack->nextStack->stackID) != ErrorCode::kSuccess) {
			return false;
		}

		if (!a_callbackSaveInterface->SaveCallback(a_storage, a_stack->callback) ||
			a_storage->WriteValue(a_stack->frames) != ErrorCode::kSuccess) {
			return false;
		}

		if (a_stack->frames != 0) {
			const auto postMismatch = [&](const char* a_detail) {
				char message[1024];
				std::snprintf(message, sizeof(message), "Internal stack frame count doesn't match actual frame count (%s) in stack %u", a_detail, static_cast<std::uint32_t>(a_stack->stackID));
				a_vm->FormatAndPostMessage(message, IVirtualMachine::Severity::kError);
			};

			BSScrapArray<StackFrame*> frames;
			frames.resize(a_stack->frames);

			auto index = a_stack->frames;
			auto frame = a_stack->top;
			while (frame && index > 0) {  // the top frame is last, so the array reads oldest first
				frames[--index] = frame;
				frame = frame->previousFrame;
			}
			if (index != 0) {
				postMismatch("internal count too big");
				return false;
			}
			if (frame) {
				postMismatch("internal count too small");
				return false;
			}

			for (std::uint32_t i = 0; i < frames.size(); ++i) {
				if (!WriteStackFrame(frames[i], a_storage, a_saveInterface, a_vm, a_stack->stackID, i)) {  // StackFrame writer, unseen
					return false;
				}
			}
		}

		return !a_stack->owningTasklet || WriteCodeTasklet(a_stack->owningTasklet.get(), a_storage); // CALL(0x12786C0, bool, a_stack->owningTasklet.get(), a_storage);  // CodeTasklet writer, unseen
	}

	// sub_141270ab0 - writes one stack record: its id, then its body; a null stack gets the null record
	bool VirtualMachine::WriteStack(SaveStorageWrapper* a_wrapper, VMStackID a_stackID, Stack* a_stack)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		if (!a_stack) {
			bool ok = a_wrapper->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess;
			ok = ok && WriteNullStackBody(a_wrapper, this, stackCallbackSaveInterface); // CALL(0x12453E0, bool, BSStorage*, IVMSaveLoadInterface*, IStackCallbackSaveInterface*)(a_wrapper, this, stackCallbackSaveInterface);  // sub_1412453e0
			if (!ok) {
				FormatAndPostMessage("Failed to write Null stack to save game", Severity::kError);
				return false;
			}
			FormatAndPostMessage("Null stack written to save game", Severity::kWarning);
			return true;
		}

		const bool ok = a_wrapper->WriteValue(a_stack->stackID) == ErrorCode::kSuccess && WriteStackBody(a_stack, a_wrapper, this, this, stackCallbackSaveInterface); // CALL(0x1244FC0, bool, Stack*, BSStorage*, IVMSaveLoadInterface*, VirtualMachine*, IStackCallbackSaveInterface*)(a_stack, a_wrapper, this, this, stackCallbackSaveInterface);  // sub_141244fc0
		if (!ok) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write stack %u to save game", static_cast<unsigned>(a_stackID));
			FormatAndPostMessage(message, Severity::kError);
		}
		return ok;
	}

	// sub_141268d80 - section 3, part 6: the saved data of every running stack
	bool VirtualMachine::WriteStacks(SaveStorageWrapper* a_wrapper)
	{
		for (auto& [stackID, stack] : allRunningStacks) {
			if (!WriteStack(a_wrapper, stackID, stack.get())) {
				FormatAndPostMessage("Unable to write stacks to save game", Severity::kError);
				return false;
			}
		}
		return true;
	}

	bool VirtualMachine::SaveGame(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool a_bForceResetState)
	{
		// TODO: SE only track for source port as we complete saving

		if (!REL::Module::IsSE()) {
			return CALL(REL::VariantID(98105, 104828, 0x127dfe0).offset(), bool, IVMSaveLoadInterface*, SaveStorageWrapper*, SkyrimScript::SaveFileHandleReaderWriter*, bool)(this, a_wrapper, a_handle, a_bForceResetState);
		}

		using ErrorCode = BSStorageDefs::ErrorCode;
		constexpr std::uint16_t kSaveVersion = 6;
		static_assert(sizeof(kSaveVersion) == 0x2);
		// Section 0: header (inlined Write<u16>; original has a buffered fast path and a virtual Write path)
		{
			if (const ErrorCode ec = a_wrapper->WriteValue(kSaveVersion); ec != ErrorCode::kSuccess) {
				return false;
			}
		}

		// Section 1: (re)build the writable tables if needed
		if (a_bForceResetState || scriptCount == 0 || arrayCount == 0 ||
			writableStringTable.stringArray == nullptr || writableStringTable.stringArray->count == 0 ||
			writeableTypeTable == nullptr || writeableTypeTable->empty()) {
			PrepareSaveTables();
		}

		// Section 2: string + type tables
		bool ok = WriteWritableStringTable(&writableStringTable, a_wrapper); // CALL(0x1251A50, bool, WritableStringTable*, SaveStorageWrapper*)(&writableStringTable, a_wrapper);  // sub_141251a50
		if (ok) {
			if (!WriteTypeTable(&writeableTypeTable, a_wrapper, this) /* CALL(0x1253280, bool, BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>**, SaveStorageWrapper*, IVMSaveLoadInterface*)(&writeableTypeTable, a_wrapper, this) */) {  // sub_141253280
				ok = false;
				errorLogger->PostErrorImpl("Failed to write type table for internal VM save data", Severity::kError);
			}
		} else {
			errorLogger->PostErrorImpl("Failed to write string table for internal VM save data", Severity::kError);
		}
		using HandleRW = SkyrimScript::SaveFileHandleReaderWriter;

		// Section 3: attached scripts, running stacks, arrays (guards release in reverse: arrays, running, attached)
		{
			BSSpinLockGuard attachedGuard(attachedScriptsLock);
			BSSpinLockGuard runningGuard(runningStacksLock);
			BSSpinLockGuard arraysGuard(arraysLock);

			ok = ok && WriteObjectTable(a_wrapper, a_handle) &&
				WriteArrayTable(a_wrapper) &&
					WriteStackTable(a_wrapper) &&
						WriteObjects(a_wrapper) &&
							WriteArrays(a_wrapper) &&
								WriteStacks(a_wrapper);
		}

		// Section 4
		{
			BSSpinLockGuard guard(funcQueueLock);
			ok = ok && CALL(0x12693C0, bool, VirtualMachine*, SaveStorageWrapper*, HandleRW*)(this, a_wrapper, a_handle);
		}

		// Section 5
		{
			BSSpinLockGuard guard(suspendQueueLock);
			ok = ok && CALL(0x1269B80, bool, VirtualMachine*, SaveStorageWrapper*, HandleRW*)(this, a_wrapper, a_handle);
		}

		// Section 6: NOTE original writes only the head stack's ID (no loop in HLIL) - see flag 2
		{
			BSSpinLockGuard guard(frozenStacksLock);
			if (ok) {
				ok = CALL(0x2A5010, ErrorCode, SaveStorageWrapper*, std::uint32_t)(a_wrapper, frozenStacksCount) == ErrorCode::kSuccess;  // sub_1402A5010
				if (ok && frozenStacksCount > 0) {
					if (frozenStacksCount > 1) {
						STUB_PENDING_RE()  // tracker: original writes only frozenStacks->stackID; verify against asm/LoadGame
					}
					ok = CALL(0x2A5010, ErrorCode, SaveStorageWrapper*, std::uint32_t)(a_wrapper, frozenStacks->stackID) == ErrorCode::kSuccess;
				}
			}
		}

		// Section 7
		{
			BSSpinLockGuard guard(objectResetLock);
			if (ok) {
				ok = CALL(0x2A5010, ErrorCode, SaveStorageWrapper*, std::uint32_t)(a_wrapper, objectsAwaitingReset.size()) == ErrorCode::kSuccess;
			}
			for (std::uint32_t i = 0; ok && i < objectsAwaitingReset.size(); ++i) {
				ok = a_wrapper->WriteValue(GetObjectSaveID(objectsAwaitingReset[i].get())) == ErrorCode::kSuccess; // ok = CALL(0xC38A90, ErrorCode, SaveStorageWrapper*, Object*)(a_wrapper, obj) == ErrorCode::kSuccess;  // sub_140C38A90 - signature provisional
			}
		}

		// Section 8: always runs
		{
			BSSpinLockGuard guard(queuedUnbindLock);
			if (ok) {
				ok = CALL(0x1269750, bool, VirtualMachine*, SaveStorageWrapper*, HandleRW*)(this, a_wrapper, a_handle);  // sub_141269750
			}
		}
		return ok;
	}

	RE_COMPLETE std::uint16_t VirtualMachine::GetSaveGameVersion()
	{
		return saveGameVersion;
	}

	void VirtualMachine::CleanupSave()
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		scriptCount = 0;
		arrayCount = 0;
		writableStringTable.Clear();
		if (writeableTypeTable != nullptr) {
			writeableTypeTable->clear();
			writeableTypeTable = nullptr;
		}
	}

	void VirtualMachine::CleanupObjects()
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard guard(objectLock);

		objectTable.clear();
		arrayTable.clear();

		ProcessArrayCleanup(0.0f);
	}

	void VirtualMachine::DropAllRunningData()
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		vmTasks.clear();

		{
			BSSpinLockGuard guard(funcQueueLock);
			// TODO: Fixup
			auto* queue = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
			FunctionMessage emptyFunctionMessage {};
			while (queue->Pop(&emptyFunctionMessage)) {}
			overflowFuncMsgs.clear();
			overflowFuncMsgs.shrink_to_fit();
			uiWaitingFunctionMessages = 0;
		}

		{
			BSSpinLockGuard guard(suspendQueueLock);
			SuspendedStack emptySuspendStack {};
			while (stacksToResume->Pop(&emptySuspendStack)) {}
			stacksToResumeOverflow->clear();
			stacksToResumeOverflow->shrink_to_fit();
			while (stacksToSuspend->Pop(&emptySuspendStack)) {}
			stacksToSuspendOverflow->clear();
			stacksToSuspendOverflow->shrink_to_fit();
		}

		{
			BSSpinLockGuard guard(runningStacksLock);
			for (auto& [stackID, stack] : allRunningStacks) {
				if (stack != nullptr) {
					auto topFrame = stack->top;
					while (topFrame != nullptr) {
						auto self = topFrame->self;
						if (self.IsObject() && self.GetObject() != nullptr) {
							self.GetObject()->UnlockFromStack(stack.get());
						}
						topFrame = topFrame->previousFrame;
						stack->PopFrame();
					}
				}
			}
			allRunningStacks.clear();
			waitingLatentReturns.clear();
			nextStackID = 0;
		}

		{
			BSSpinLockGuard guard(frozenStacksLock);
			auto frozenStack = frozenStacks;
			while (frozenStack != nullptr) {
				const auto nextFrozenStack = frozenStack->nextStack;
				frozenStack->nextStack = nullptr;
				frozenStack = nextFrozenStack;
			}
			frozenStacks = nullptr;
			frozenStacksCount = 0;
		}

		{
			BSSpinLockGuard guard(attachedScriptsLock);
			for (auto &[handle, scripts] : attachedScripts) {
				for (auto& script : scripts) {
					script->ReleaseProperties();
				}
				scripts.clear();
			}
			attachedScripts.clear();

			for (const auto& object : objectsAwaitingCleanup) {
				object->ReleaseProperties();
			}
			objectsAwaitingCleanup.clear();
			objectsAwaitingCleanup.shrink_to_fit();
		}

		{
			BSSpinLockGuard guard(objectResetLock);
			objectsAwaitingReset.clear();
			objectsAwaitingReset.shrink_to_fit();
		}

		{
			BSSpinLockGuard guard(arraysLock);
			for (auto& array : arrays) {
				if (array != nullptr) {
					// TODO: Should this be built into the array?
					for (auto& var : *array) {
						var = Variable();
					}
				}
			}
			arrays.clear();
			arrays.shrink_to_fit();
		}

		{
			BSSpinLockGuard guard(queuedUnbindLock);
			queuedUnbinds.clear();
			queuedUnbinds.shrink_to_fit();
		}
	}

	RE_COMPLETE std::uint64_t VirtualMachine::GetObjectSaveID(Object* a_obj) { return reinterpret_cast<std::uint64_t>(a_obj); }
	RE_COMPLETE void VirtualMachine::Unk_09() {} // nullsub

	bool VirtualMachine::GetSavedObject(VMHandle a_handle, BSTSmartPointer<Object>& a_out)
	{
		BSSpinLockGuard guard(objectLock);
		a_out = nullptr;
		if (objectTable.contains(a_handle)) {
			a_out = objectTable.find(a_handle)->second;
			return true;
		}
		return false;
	}

	RE_COMPLETE std::uint64_t VirtualMachine::GetArraySaveID(Array* a_array) { return reinterpret_cast<std::uint64_t>(a_array); }
	RE_COMPLETE void VirtualMachine::Unk_0C() {} // nullsub

	bool VirtualMachine::GetSavedArray(const VMHandle a_handle, BSTSmartPointer<Array>& a_out)
	{
		BSSpinLockGuard guard(objectLock);
		a_out = nullptr;
		if (arrayTable.contains(a_handle)) {
			a_out = arrayTable.find(a_handle)->second;
			return true;
		}
		return false;
	}
	bool VirtualMachine::ReadVMHandle(LoadStorageWrapper* a_wrapper, VMHandle& a_outHandle)
	{
		a_outHandle = 0;
		VMHandle handle;
		auto code = BSStorageDefs::ErrorCode::kSuccess;

		if (saveGameVersion < 5) {
			// LE save games
			code = a_wrapper->Read(4, reinterpret_cast<std::byte*>(&handle));
		} else {
			// Modern SE save game?
			code = a_wrapper->Read(8, reinterpret_cast<std::byte*>(&handle));
		}

		if (code == BSStorageDefs::ErrorCode::kSuccess) {
			if (a_wrapper->swapBytes) {
				handle = std::byteswap(handle);
			}
			a_outHandle = handle;
			return true;
		}
		return false;
	}

	bool VirtualMachine::GetStackByID(VMStackID a_stackID, BSTSmartPointer<Stack>& a_out)
	{
		BSSpinLockGuard guard(runningStacksLock);
		a_out = nullptr;

		if (allRunningStacks.contains(a_stackID)) {
			a_out = allRunningStacks.find(a_stackID)->second;
			return true;
		}
		return false;
	}

	RE_COMPLETE WritableStringTable* VirtualMachine::GetWritableStringTable() { return &writableStringTable;}
	RE_COMPLETE const WritableStringTable* VirtualMachine::GetWritableStringTable2(){ return GetWritableStringTable(); }
	RE_COMPLETE ReadableStringTable* VirtualMachine::GetReadableStringTable() { return &readableStringTable; }
	RE_COMPLETE BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>** VirtualMachine::GetWritableTypeTable() { return &writeableTypeTable; }
	RE_COMPLETE const BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>** VirtualMachine::GetWritableTypeTable2()
	{
		return const_cast<const BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>**>(GetWritableTypeTable());
	}

	RE_COMPLETE BSTHashMap<BSFixedString, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>>** VirtualMachine::GetReadableTypeTable() { return &readableTypeTable;}

	bool VirtualMachine::CreateEmptyTasklet(Stack* a_stack, BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>& a_outTasklet)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk15);

		const auto tasklet = reinterpret_cast<RE::BSScript::Internal::CodeTasklet*>(new CodeTasklet(a_stack, this, errorLogger));
		a_outTasklet = BSTSmartPointer(tasklet);
		return true;
	}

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

	void VirtualMachine::DumpRunningStacksToLog()
	{
		// Original: BSTScrapSet<VMStackID> on the thread scrap heap
		std::unordered_set<VMStackID> dumpedStacks;

		// Zero-frame stacks are calls that haven't started: dump them with their pending call and remember them
		// so the running-stacks pass skips them. Stacks that already have frames are left to that pass.
		const auto dumpIfPending = [&](Stack* a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query) {
			if (a_stack->frames == 0) {
				dumpedStacks.insert(a_stack->stackID);
				CALL(REL::VariantID(97754, 104492, 0x129bd90).offset(), void, Stack*, const BSTSmartPointer<IFuncCallQuery>&, ErrorLogger*)(a_stack, a_query, errorLogger);  // Stack::DumpDebugInfo
			}
		};

		// sub_14126b390 followed by the matching overflow array
		const auto dumpSuspendQueue = [&](BSTCommonStaticMessageQueue<SuspendedStack, 128>& a_queue, BSTArray<SuspendedStack>& a_overflow) {
			{
				MessageQueueLockGuard queueGuard(a_queue.lock);

				auto*         entries = reinterpret_cast<SuspendedStack*>(a_queue.queueBuffer);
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
					CALL(REL::VariantID(97753, 104491, 0x129b890).offset(), void, Stack*, ErrorLogger*)(stack.get(), errorLogger);  // PrintStackTrace
				}
			}
		}
	}
	bool VirtualMachine::GetPropertyInfo(const BSTSmartPointer<ObjectTypeInfo>& a_objectType, const char* a_propertyName, BSTSmartPointer<ObjectTypeInfo>& a_outType, PropertyTypeInfo& a_outInfo)
	{
		if (a_objectType == nullptr) {
			return false;
		}

		const BSFixedString propertyName = a_propertyName != nullptr ? a_propertyName : "";

		for (size_t i = 0; i < a_objectType->GetNumProperties(); i++) {
			if (auto [name, info] = a_objectType->GetPropertyIter()[i]; name == propertyName) {
				a_outInfo = info;
				a_outType = a_objectType;
				return true;
				break;
			}
		}

		// Source-level type info re-casting
		const auto correctedParentInfo = BSTSmartPointer(reinterpret_cast<ObjectTypeInfo*>(a_objectType->GetParent()));

		// Recursive walk up the parent chain to find the property info
		return GetPropertyInfo(correctedParentInfo, a_propertyName, a_outType, a_outInfo);
	}

	bool VirtualMachine::GetMemberMethod(const BSTSmartPointer<ObjectTypeInfo>& a_objectType, const BSFixedString& a_fnName, const BSFixedString& a_stateName, BSTSmartPointer<ObjectTypeInfo>& a_outType, BSTSmartPointer<IFunction>& a_outFunc)
	{
		// Locate member method through the parent chain, falling back to empty state if no state-specific variant found

		if (a_objectType == nullptr) {
			return false;
		}

		BSTSmartPointer<ObjectTypeInfo> currentObjectType = a_objectType;
		while (currentObjectType != nullptr) {
			currentObjectType->LookupMemberFunction(a_stateName, a_fnName, a_outFunc, true);
			if (a_outFunc != nullptr) {
				a_outType = currentObjectType;
				return true;
			}

			// Source-level type info re-casting
			currentObjectType = BSTSmartPointer(reinterpret_cast<ObjectTypeInfo*>(currentObjectType->GetParent()));
		}

		// If no function for the specific state found, retry with default state
		if (!a_stateName.empty()) {
			return GetMemberMethod(a_objectType, a_fnName, "", a_outType, a_outFunc);
		}

		return false;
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

	RE_COMPLETE void VirtualMachine::PushTask(CodeTasklet* a_tasklet)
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

	bool VirtualMachine::QueueFunctionCall(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query)
	{
		if (profilePolicy != nullptr) {
			profilePolicy->StackFramePushQueued(a_stack->stackID, a_stack->frames, a_query);
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		BSSpinLockGuard funcQueueGuard(funcQueueLock);
		FunctionMessage functionMessage {};
		functionMessage.type = FunctionMessage::Type::kCall;
		functionMessage.stack = a_stack;
		functionMessage.funcQuery = a_query;

		// TODO: Simplify when funcMsgQueue properly setup
		auto* realFuncMsgQueue = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
		bool pushed = realFuncMsgQueue->Push(&functionMessage);

		if (!pushed) {
			overflowFuncMsgs.push_back(functionMessage);
			pushed = true;
		}

		uiWaitingFunctionMessages += 1;

		return pushed;
	}

	void VirtualMachine::QueueReturn(const BSTSmartPointer<Stack>& a_stack)
	{
		if (profilePolicy != nullptr) {
			const auto owningFunction = a_stack->top->owningFunction;
			profilePolicy->StackFramePopQueued(a_stack->stackID, a_stack->frames - 1, a_stack->top->self, owningFunction->GetObjectTypeName(), owningFunction->GetStateName(), owningFunction->GetName());
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard funcQueueGuard(funcQueueLock);

		FunctionMessage functionMessage {};
		functionMessage.type = FunctionMessage::Type::kReturn;
		functionMessage.stack = a_stack;
		functionMessage.funcQuery = nullptr;

		// TODO: Simplify when funcMsgQueue properly setup
		auto* realFuncMsgQueue = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
		bool pushed = realFuncMsgQueue->Push(&functionMessage);

		if (!pushed) {
			overflowFuncMsgs.push_back(functionMessage);
		}

		uiWaitingFunctionMessages += 1;
	}

	bool VirtualMachine::StartScriptExecution(const BSTSmartPointer<Stack>& a_stack)
	{
		if (a_stack->owningTasklet != nullptr) {
			a_stack->owningTasklet->resumeReason = ::Internal::CodeTasklet::ResumeReason::kFunctionCall;
		} else {
			const auto newTasklet = new CodeTasklet(a_stack.get(), this, errorLogger);
			a_stack->owningTasklet = BSTSmartPointer(reinterpret_cast<RE::BSScript::Internal::CodeTasklet*>(newTasklet));
		}

		PushTask(reinterpret_cast<CodeTasklet*>(a_stack->owningTasklet.get()));
		return true;
	}

	// TODO: Simplify this spaghetti code. It works as-is currently
	VirtualMachine::FunctionCallStatus VirtualMachine::AttemptFunctionCall(BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query, bool a_callingFromTasklets)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		FunctionCallStatus result = FunctionCallStatus::kStalled;
		IFuncCallQuery::CallType callType {};
		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectTypeInfo {};
		BSFixedString fnName = "";
		Variable functionSelf {};
		BSScrapArray<Variable> args {};

		// ---------------- Guard checks before calling function ------------------------------

		// Check 1: No call information
		if (a_query == nullptr || !a_query->GetFunctionCallInfo(callType, objectTypeInfo, fnName, functionSelf, args)) {
			FormatAndPostError(errorLogger, a_stack, Severity::kError, "Unable to obtain function call information - returning None");
			a_stack->returnValue = Variable();
			return AttemptFunctionReturn(a_stack, false, a_callingFromTasklets) ? FunctionCallStatus::kComplete : FunctionCallStatus::kStalled;
		}

		// Check 2: Null object on non-static method
		auto selfIsNull = !functionSelf.IsObject() || functionSelf.GetObject() == nullptr;
		if (callType != IFuncCallQuery::CallType::kStatic && selfIsNull) {
			FormatAndPostError(errorLogger, a_stack, Severity::kError, "Cannot call %s() on a None object, aborting function call", fnName.c_str());
			a_stack->returnValue = Variable();
			return AttemptFunctionReturn(a_stack, false, a_callingFromTasklets) ? FunctionCallStatus::kComplete : FunctionCallStatus::kStalled;
		}

		// Check 3: Call on invalid object
		if (!selfIsNull && !functionSelf.GetObject()->valid) {
			FormatAndPostError(errorLogger, a_stack, Severity::kError, "%s.%s() being called on an invalid object, aborting function call", objectTypeInfo->GetName(), fnName.c_str());
			a_stack->returnValue = Variable();
			return AttemptFunctionReturn(a_stack, false, a_callingFromTasklets) ? FunctionCallStatus::kComplete : FunctionCallStatus::kStalled;
		}

		// Check 4: Call on object initializing, but stack is not the initializer
		if (!selfIsNull) {
			auto selfObj = functionSelf.GetObject();

			const auto selfObjConstructed = selfObj->constructed;
			const auto isInitializeStack = a_stack->stackType == Stack::StackType::kInitialize || a_stack->stackType == Stack::StackType::kPropertyInitialize;

			if (!selfObjConstructed || (!selfObj->initialized && !isInitializeStack)) {
				if (!a_callingFromTasklets) {
					SuspendStack(a_stack, a_query);
					a_stack->state = Stack::State::kWaitingOnOtherStackForCall;
					return FunctionCallStatus::kStalled;
				}

				QueueFunctionCall(a_stack, a_query);
				return FunctionCallStatus::kStalled;
			}
		}

		auto topFrame = a_stack->top;

		Variable topSelf = topFrame != nullptr ? topFrame->self : Variable();

		char functionLockAcquired = false;
		char abortCall = false;
		char functionLockNewlyAcquired = false;

		// TODO: Appears to do the lock/unlock mechanism, ensuring only one stack runs in a given script object's instance
		if (functionSelf == topSelf) {
			functionLockAcquired = true;
		} else {
			if (topSelf.GetObject() != nullptr) {
				topSelf.GetObject()->UnlockFromStack(a_stack.get());
			}

			if (!functionSelf.IsObject() || functionSelf.GetObject() == nullptr) {
				functionLockAcquired = true; // Technically lock acquired even though it's not actually needed
			} else if (!functionSelf.GetObject()->TryLockToStack(a_stack.get())) {
				if (!a_callingFromTasklets) {
					SuspendStack(a_stack, a_query);
					a_stack->state = Stack::State::kWaitingOnOtherStackForCall;
				} else {
					QueueFunctionCall(a_stack, a_query);
				}
				functionLockAcquired = false;
			} else {
				functionLockNewlyAcquired = true;
				functionLockAcquired = true;
			}
		}

		// topSelf copy goes out of scope, implied cleanup here

		if (!functionLockAcquired) {
		}
		else {
			bool functionAcquired = true;
			BSTSmartPointer<ObjectTypeInfo> targetTypeInfo = nullptr;
			BSTSmartPointer<IFunction> function = nullptr;
			switch (callType) {
			case IFuncCallQuery::CallType::kMember:
			{
				auto fixedObjectTypeInfo = reinterpret_cast<ObjectTypeInfo*>(objectTypeInfo.get());
				auto fixedSmartObject = BSTSmartPointer(fixedObjectTypeInfo);
				if (!GetMemberMethod(fixedSmartObject, fnName, functionSelf.GetObject()->currentState, targetTypeInfo, function)) {
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Method %s not found on %s. Aborting call and returning None", fnName.c_str(), objectTypeInfo->GetName());
					functionAcquired = false;
					abortCall = true;
				} else {
					functionSelf.SetObject(functionSelf.GetObject(), targetTypeInfo->GetRawType());
				}
				break;
			}
			case IFuncCallQuery::CallType::kStatic:
			{
				objectTypeInfo->LookupStaticFunction(fnName, function, true);

				if (function == nullptr) {
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Static function %s not found on object %s. Aborting call and returning None", fnName.c_str(), objectTypeInfo->GetName());
					abortCall = true;
					functionAcquired = false;
				}
				break;
			}
			case IFuncCallQuery::CallType::kGetter:
			case IFuncCallQuery::CallType::kSetter:
			{
				// TODO: likely a "default" case fallthrough?
				if ((int32_t) callType - 2 > 1) {
					break;
				}

				PropertyTypeInfo propertyTypeInfo {};
				auto fixedObjectTypeInfo = reinterpret_cast<ObjectTypeInfo*>(objectTypeInfo.get());
				auto fixedSmartObject = BSTSmartPointer(fixedObjectTypeInfo);
				if (!GetPropertyInfo(fixedSmartObject, fnName.c_str(), targetTypeInfo, propertyTypeInfo)) {
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Property %s not found on %s. Aborting call and returning None", fnName.c_str(), objectTypeInfo->GetName());
					abortCall = true;
					functionAcquired = false;
				} else {
					functionSelf.SetObject(functionSelf.GetObject(), targetTypeInfo->GetRawType());

					if (callType == IFuncCallQuery::CallType::kGetter) {
						propertyTypeInfo.GetGetFunction(function);
					} else {
						propertyTypeInfo.GetSetFunction(function);
					}

					if (function == nullptr) {
						FormatAndPostError(errorLogger, a_stack, Severity::kError, "Property %s for property %s not found on %s. Aborting call and returning None",
							callType == IFuncCallQuery::CallType::kGetter ? "getter" : "setter", fnName.c_str(), objectTypeInfo->GetName());

						abortCall = true;
						functionAcquired = false;
					}
				}
				break;
			}
			}

			if (functionAcquired == false) {
			}
			else {
				bool functionCallableFromTasklets = function->CanBeCalledFromTasklets();

				if (!a_callingFromTasklets || functionCallableFromTasklets) {
					if (!ValidateSignatureAndFixupNones(function, args, errorLogger, a_stack)) {
						abortCall = true;
						if (abortCall) {
							if (functionLockNewlyAcquired) {
								if (functionSelf.IsObject() && functionSelf.GetObject() != nullptr) {
									functionSelf.GetObject()->UnlockFromStack(a_stack.get());
								}
							}

							a_stack->returnValue = Variable();
							return AttemptFunctionReturn(a_stack, false, a_callingFromTasklets) ? FunctionCallStatus::kComplete : FunctionCallStatus::kStalled;
						}
						return FunctionCallStatus::kStalled;
					}

					switch (a_stack->PushFrame(function, objectTypeInfo, functionSelf, args)) {
					case IMemoryPagePolicy::AllocationStatus::kSuccess:
					{
						auto callResult = function->Call(a_stack, errorLogger, reinterpret_cast<RE::BSScript::Internal::VirtualMachine*>(this), a_callingFromTasklets);

						if (callResult == IFunction::CallResult::kFailedRetry) {
							a_stack->PopFrame();

							if (functionLockNewlyAcquired) {
								functionSelf.GetObject()->UnlockFromStack(a_stack.get());
							}

							SuspendStack(a_stack, a_query);
							a_stack->state = Stack::State::kRetryCall;
						} else if (callResult == IFunction::CallResult::kFailedAbort) {
							a_stack->PopFrame();
							abortCall = true;
						} else if (callResult != IFunction::CallResult::kCompleted) {
							if (callResult == IFunction::CallResult::kSetupForVM) {
								result = FunctionCallStatus::kRunning;
							}
						} else {
							if (AttemptFunctionReturn(a_stack, true, a_callingFromTasklets)) {
								result = FunctionCallStatus::kComplete;
							}
						}
						break;
					}
					case IMemoryPagePolicy::AllocationStatus::kFailed:
					{
						FormatAndPostError(errorLogger, a_stack, Severity::kError, "Unable to push new stack frame to call %s.%s()", objectTypeInfo->GetName(), fnName.c_str());
						abortCall = true;
						if (abortCall) {
							if (functionLockNewlyAcquired) {
								if (functionSelf.IsObject() && functionSelf.GetObject() != nullptr) {
									functionSelf.GetObject()->UnlockFromStack(a_stack.get());
								}
							}

							a_stack->returnValue = Variable();
							return AttemptFunctionReturn(a_stack, false, a_callingFromTasklets) ? FunctionCallStatus::kComplete : FunctionCallStatus::kStalled;
						}
						return FunctionCallStatus::kStalled;
						break;
					}
					case IMemoryPagePolicy::AllocationStatus::kOutOfMemory:
					{
						SuspendStack(a_stack, a_query);
						a_stack->state = Stack::State::kWaitingOnMemory;
						if (functionLockNewlyAcquired) {
							functionSelf.GetObject()->UnlockFromStack(a_stack.get());
						}
						break;
					}
					}
				}
				else {
					QueueFunctionCall(a_stack, a_query);
				}
			}
		}

		if (abortCall) {
			if (functionLockNewlyAcquired) {
				if (functionSelf.IsObject() && functionSelf.GetObject() != nullptr) {
					functionSelf.GetObject()->UnlockFromStack(a_stack.get());
				}
			}

			a_stack->returnValue = Variable();
			return AttemptFunctionReturn(a_stack, false, a_callingFromTasklets) ? FunctionCallStatus::kComplete : FunctionCallStatus::kStalled;
		}

		return result;
	}

	// TODO: a_frameCompleted is accurate, but not correct for describing what behavior `AttemptFunctionReturn` should do when true/false
	// TODO: Simplify spagetti code, work as-is so logic must be functionally intact
	bool VirtualMachine::AttemptFunctionReturn(BSTSmartPointer<Stack>& a_stack, bool a_frameCompleted, bool a_callingFromTasklets)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		auto top = a_frameCompleted ? a_stack->top : nullptr;

		auto topSelf = top != nullptr ? top->self : Variable();

		auto topSelfObj = topSelf.IsObject() ? topSelf.GetObject() : nullptr;

		auto stackFrame = a_frameCompleted ? top->previousFrame : a_stack->top;

		auto stackFrameSelfObj = stackFrame != nullptr && stackFrame->self.IsObject() ? stackFrame->self.GetObject() : nullptr;

		const bool initializedObjOrInitializingStack = stackFrameSelfObj != nullptr && (stackFrameSelfObj->initialized || a_stack->stackType == Stack::StackType::kInitialize ||
			a_stack->stackType == Stack::StackType::kPropertyInitialize);
		if (stackFrameSelfObj == nullptr || initializedObjOrInitializingStack) {
			if (stackFrameSelfObj == topSelfObj) {
				if (a_frameCompleted) {
					a_stack->PopFrame();
				}

				if (a_stack->frames != 0) {
					auto owningTasklet = BSTSmartPointer(reinterpret_cast<CodeTasklet*>(a_stack->owningTasklet.get()));
					if (owningTasklet == nullptr) {
						FormatAndPostError(errorLogger, a_stack, Severity::kError, "Unable to resume function (missing tasklet information) - returning None");
						a_stack->returnValue = Variable();
						QueueReturn(a_stack);
						return false;
					} else if (!a_callingFromTasklets) {
						owningTasklet->resumeReason = CodeTasklet::ResumeReason::kFunctionReturn;
						PushTask(owningTasklet.get());
						return false;
					} else {
						return true;
					}
				} else {
					a_stack->state = Stack::State::kFinished;
					auto callback = a_stack->callback;
					if (callback != nullptr) {
						callback->operator()(a_stack->returnValue);
					}

					CleanupStack(a_stack);

					if (topSelfObj != nullptr) {
						if (a_stack->stackType != Stack::StackType::kPropertyInitialize) {
							if (a_stack->stackType == Stack::StackType::kInitialize) {
								topSelfObj->initialized = true;
							}
						} else if (topSelfObj->remainingPropsToInit > 0) {
                            if (topSelfObj->remainingPropsToInit != 0) {
                            	topSelfObj->remainingPropsToInit--;
                            }

							if (topSelfObj->remainingPropsToInit == 0) {
								DispatchObjectInit(topSelfObj);
							}
						}
					}
					return false;
				}
			} else {
				if (topSelfObj != nullptr) {
					topSelfObj->UnlockFromStack(a_stack.get());
				}

				if (stackFrameSelfObj == nullptr) {
					// TODO: Goes up to a_frameCompleted branch, copied here but should be simplified
					if (a_frameCompleted) {
						a_stack->PopFrame();
					}

					if (a_stack->frames != 0) {
						auto owningTasklet = BSTSmartPointer(reinterpret_cast<CodeTasklet*>(a_stack->owningTasklet.get()));
						if (owningTasklet == nullptr) {
							FormatAndPostError(errorLogger, a_stack, Severity::kError, "Unable to resume function (missing tasklet information) - returning None");
							a_stack->returnValue = Variable();
							QueueReturn(a_stack);
							return false;
						} else if (!a_callingFromTasklets) {
							owningTasklet->resumeReason = CodeTasklet::ResumeReason::kFunctionReturn;
							PushTask(owningTasklet.get());
							return false;
						} else {
							return true;
						}
					} else {
						a_stack->state = Stack::State::kFinished;
						auto callback = a_stack->callback;
						if (callback != nullptr) {
							callback->operator()(a_stack->returnValue);
						}

						CleanupStack(a_stack);

						if (topSelfObj != nullptr) {
							if (a_stack->stackType != Stack::StackType::kPropertyInitialize) {
								if (a_stack->stackType == Stack::StackType::kInitialize) {
									topSelfObj->initialized = true;
								}
							} else if (topSelfObj->remainingPropsToInit > 0) {
								if (topSelfObj->remainingPropsToInit != 0) {
									topSelfObj->remainingPropsToInit--;
								}

								if (topSelfObj->remainingPropsToInit == 0) {
									DispatchObjectInit(topSelfObj);
								}
							}
						}
						return false;
					}

				}
				if (stackFrameSelfObj->TryLockToStack(a_stack.get())) {
					// TODO: Goes up to a_frameCompleted branch, skipping the branch check, copied here but should be simplified
					if (a_frameCompleted) {
						a_stack->PopFrame();
					}

					if (a_stack->frames != 0) {
						auto owningTasklet = BSTSmartPointer(reinterpret_cast<CodeTasklet*>(a_stack->owningTasklet.get()));
						if (owningTasklet == nullptr) {
							FormatAndPostError(errorLogger, a_stack, Severity::kError, "Unable to resume function (missing tasklet information) - returning None");
							a_stack->returnValue = Variable();
							QueueReturn(a_stack);
							return false;
						} else if (!a_callingFromTasklets) {
							owningTasklet->resumeReason = CodeTasklet::ResumeReason::kFunctionReturn;
							PushTask(owningTasklet.get());
							return false;
						} else {
							return true;
						}
					} else {
						a_stack->state = Stack::State::kFinished;
						auto callback = a_stack->callback;
						if (callback != nullptr) {
							callback->operator()(a_stack->returnValue);
						}

						CleanupStack(a_stack);

						if (topSelfObj != nullptr) {
							if (a_stack->stackType != Stack::StackType::kPropertyInitialize) {
								if (a_stack->stackType == Stack::StackType::kInitialize) {
									topSelfObj->initialized = true;
								}
							} else if (topSelfObj->remainingPropsToInit > 0) {
								if (topSelfObj->remainingPropsToInit != 0) {
									topSelfObj->remainingPropsToInit--;
								}

								if (topSelfObj->remainingPropsToInit == 0) {
									DispatchObjectInit(topSelfObj);
								}
							}
						}
						return false;
					}

				}

				if (!a_callingFromTasklets) {
					SuspendStack(a_stack, nullptr);
					a_stack->state = a_frameCompleted ? Stack::State::kWaitingOnOtherStackForReturn : Stack::State::kWaitingOnOtherStackForReturnNoPop;
					return false;
				} else {
					QueueReturn(a_stack);
					return false;
				}
			}
		} else if (!a_callingFromTasklets) {
			QueueReturn(a_stack);
			return false;
		} else {
			SuspendStack(a_stack, nullptr);
			a_stack->state = a_frameCompleted ? Stack::State::kWaitingOnOtherStackForReturn : Stack::State::kWaitingOnOtherStackForReturnNoPop;
			return false;
		}
	}

	void VirtualMachine::SuspendStack(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query) const
	{
		BSSpinLockGuard suspendGuard(suspendQueueLock);
		auto suspendedStack = SuspendedStack {.stack = a_stack, .funcCallQuery = a_query };
		const bool pushed = stacksToSuspend->Push(&suspendedStack);
		if (!pushed) {
			stacksToSuspendOverflow->push_back(suspendedStack);
		}
	}

	void VirtualMachine::CreateStack(Stack::StackType a_type, BSTSmartPointer<IStackCallbackFunctor>& a_callbackFunctor, BSTSmartPointer<Stack>& a_outStack)
	{
		BSSpinLockGuard runningStacksGuard(runningStacksLock);

		// Assumption: `nextStackID` passed to the actual creator is valid, as this function loops to find the next free stack ID
		CreateStackImpl(nextStackID, a_type, a_callbackFunctor, a_outStack);
		nextStackID++;
		while (allRunningStacks.contains(nextStackID)) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "warning: stack id %d already used - checking next one", nextStackID);
			nextStackID++;
		}
	}

	void VirtualMachine::CleanupStack(const BSTSmartPointer<Stack>& a_stack)
	{
		if (a_stack == nullptr) {
			return;
		}

		BSSpinLockGuard runningStacksGuard(runningStacksLock);

		if (!allRunningStacks.contains(a_stack->stackID)) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "warning: stack id %d has already been cleaned up - ignoring cleanup request", a_stack->stackID);
		} else {
			allRunningStacks.erase(a_stack->stackID);
		}
	}

	bool VirtualMachine::FindBoundObjectNoLock(VMHandle a_handle, const char* a_className, BSTSmartPointer<Object>& a_result, bool requireExactMatch) const
	{
		a_result = nullptr;
		if (!attachedScripts.contains(a_handle)) {
			return false;
		}

		const auto attachedScriptObjects = &attachedScripts.find(a_handle)->second;

		const BSFixedString className = a_className ? a_className : "";
		for (const auto& scriptObject : *attachedScriptObjects) {
			auto typeInfo = scriptObject->type;
			while (typeInfo != nullptr) {
				if (typeInfo->name == className) {
					a_result = BSTSmartPointer(scriptObject.get());
					return true;
				}

				typeInfo = typeInfo->parentTypeInfo;
				if (requireExactMatch) {
					// Exact match does not walk the parent chain
					typeInfo = nullptr;
				}
			}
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
		for (auto it = objectsAwaitingReset.begin(); it != objectsAwaitingReset.end();) {
			auto currentTime = std::chrono::steady_clock::now();
			auto microSecondsElapsed = std::chrono::duration_cast<std::chrono::microseconds>(currentTime - startTime).count();
			if (microSecondsElapsed > totalBudgetMicroseconds) {
				break;
			}

			auto object = *it;

			if (AttemptObjectReset(object)) {
				it = objectsAwaitingReset.erase(it);
			} else {
				++it;
			}
		}
	}

	void VirtualMachine::ProcessMessageQueue(float a_budgetMS, uint32_t& a_outRunningStacksCount, uint32_t& a_outFunctionMsgCount)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		const auto totalBudgetMicroseconds = static_cast<long long>(a_budgetMS * 1000); // budget in microseconds
		const auto startTime = std::chrono::steady_clock::now();

		runningStacksLock.Lock();
		a_outRunningStacksCount = allRunningStacks.size();
		runningStacksLock.Unlock();

		funcQueueLock.Lock();
		a_outFunctionMsgCount = uiWaitingFunctionMessages;
		funcQueueLock.Unlock();

		long long microSecondsElapsed = 0;
		FunctionMessage message;
		while (microSecondsElapsed < totalBudgetMicroseconds)
		{
			funcQueueLock.Lock();
			const bool popped = PopNextFunctionMessage(message);
			funcQueueLock.Unlock();

			if (!popped) {
				// Nothing left to process
				break;
			}

			switch (message.type) {
			case FunctionMessage::Type::kCall:
			{
				AttemptFunctionCall(message.stack, message.funcQuery, false);
				break;
			}
			case FunctionMessage::Type::kReturn:
			{
				AttemptFunctionReturn(message.stack, true, false);
				break;
			}
			default:
			{
				FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Internal Error: Unknown function message");
			}
			}

			auto currentTime = std::chrono::steady_clock::now();
			microSecondsElapsed = std::chrono::duration_cast<std::chrono::microseconds>(currentTime - startTime).count();
		}
	}

	void VirtualMachine::ProcessObjectCleanup(float a_budgetMS, uint32_t& a_outDetachObjectCount)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  guard(attachedScriptsLock);
		a_outDetachObjectCount = objectsAwaitingCleanup.size();

		RoundRobinCleanup(a_budgetMS, objectsAwaitingCleanup, nextObjectToClean, [this](BSTSmartPointer<Object>& a_object) {
			if (a_object == nullptr) {
				return true;
			}
			if (a_object->GetOwningStack() == nullptr) {
				BreakObjectCircularReferences(a_object, handlePolicy->EmptyHandle());
			}
			return a_object->handleRef.GetRef() <= 1;
		});
	}

	void VirtualMachine::ProcessArrayCleanup(float a_budgetMS)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  guard(arraysLock);

		RoundRobinCleanup(a_budgetMS, arrays, nextArrayToClean, [](const BSTSmartPointer<Array>& a_array) {
			return a_array == nullptr || a_array->GetRefCount() == 1;
		});
	}

	void VirtualMachine::ProcessResumeQueue(const float a_budgetMS, uint32_t& a_suspendedStacksCount)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto totalBudgetMicroseconds = static_cast<long long>(a_budgetMS * 1000);  // budget in microseconds
		auto       startTime = std::chrono::steady_clock::now();
		const auto elapsedMicroseconds = [&startTime] {
			return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - startTime).count();
		};

		// NOTE: Interestingly, frozen stacks is *not* locked here with frozenStacksLock (Update already holds it)
		auto                   currentStack = frozenStacks;
		BSTSmartPointer<Stack> lastFrozenStack = nullptr;

		// Original skips the whole frozen-stack walk when the budget is already exceeded on entry
		if (elapsedMicroseconds() <= totalBudgetMicroseconds) {
			// Run through the frozen stack chain, thawing each stack and updating the chain for successful thaws
			while (currentStack != nullptr) {
				if (!AttemptStackThaw(currentStack)) {
					lastFrozenStack = currentStack;
					currentStack = currentStack->nextStack;
				} else {
					const auto nextStack = currentStack->nextStack;
					if (lastFrozenStack == nullptr) {
						this->frozenStacks = nextStack;               // no failed predecessor: this stack is the head
					} else {
						lastFrozenStack->nextStack = nextStack;       // stack1 -> thawed -> stack3 becomes stack1 -> stack3
					}
					currentStack->nextStack = nullptr;                // thawed stack no longer part of the chain
					currentStack = nextStack;
					frozenStacksCount--;
				}

				// Strict compare, like the original: exactly-on-budget still continues
				if (elapsedMicroseconds() > totalBudgetMicroseconds) {
					break;
				}
			}
		}

		SuspendedStack suspendedStack {};
		// Overstressed ignores the budget; otherwise the timer is re-read here rather than reusing the frozen walk's result
		bool continueProcessing = overstressed || elapsedMicroseconds() <= totalBudgetMicroseconds;

		{
			BSSpinLockGuard guard(suspendQueueLock);
			a_suspendedStacksCount = stacksToSuspendOverflow->size() + stacksToSuspend->numEntries + stacksToResume->numEntries + stacksToResumeOverflow->size();

			const auto currentStacksToResume = stacksToSuspend;
			const auto currentStacksToResumeOverFlow = stacksToSuspendOverflow;
			stacksToSuspend = stacksToResume;
			stacksToSuspendOverflow = stacksToResumeOverflow;
			stacksToResume = currentStacksToResume;
			stacksToResumeOverflow = currentStacksToResumeOverFlow;

			// First pop happens inside the same critical section as the swap
			if (continueProcessing) {
				continueProcessing = PopNextStackToResume(suspendedStack);
			}
		}

		while (continueProcessing) {
			const auto heldStack = suspendedStack.stack;  // original keeps a reference across the dispatch and the next pop

			// TODO: Unsure why the stack is looked up by its own ID, appears to validate its in the runningStacks? Unsure why that is needed
			BSTSmartPointer<Stack> stack = nullptr;
			if (GetStackByID(heldStack->stackID, stack)) {
				switch (heldStack->state.get()) {
				case Stack::State::kWaitingOnMemory:
				case Stack::State::kWaitingOnOtherStackForCall:
				case Stack::State::kRetryCall:
				{
					suspendedStack.stack->state = Stack::State::kRunning;
					AttemptFunctionCall(suspendedStack.stack, suspendedStack.funcCallQuery, false);
					break;
				}
				case Stack::State::kWaitingOnOtherStackForReturn:
				{
					suspendedStack.stack->state = Stack::State::kRunning;
					AttemptFunctionReturn(suspendedStack.stack, true, false);
					break;
				}
				case Stack::State::kWaitingOnOtherStackForReturnNoPop:
				case Stack::State::kRetryReturnNoPop:
				{
					suspendedStack.stack->state = Stack::State::kRunning;
					AttemptFunctionReturn(suspendedStack.stack, false, false);
					break;
				}
				case Stack::State::kRunning:
				case Stack::State::kFinished:
				case Stack::State::kWaitingOnLatentFunction:
				{
					// Nothing to do for these cases
					break;
				}
				}
			}

			// Original re-takes the lock first, then evaluates the budget/overstress check and pops inside it
			BSSpinLockGuard guard(suspendQueueLock);
			if (!overstressed || stacksToResume->numEntries == 0) {
				continueProcessing = elapsedMicroseconds() <= totalBudgetMicroseconds;
			} else {
				// Overstressed VM only counts budget from the moment of non-overstressed and/or empty `stacksToResume`; keep going
				startTime = std::chrono::steady_clock::now();
			}
			if (continueProcessing) {
				continueProcessing = PopNextStackToResume(suspendedStack);
			}
		}
	}

	void VirtualMachine::DispatchObjectInit(const BSTSmartPointer<Object>& a_object)
	{
		const auto objectTypeInfo = BSTSmartPointer(reinterpret_cast<ObjectTypeInfo*>(a_object->type.get()));
		BSTSmartPointer<ObjectTypeInfo> functionTypeInfo = nullptr;
		BSTSmartPointer<IFunction> function = nullptr;
		bool methodFound = GetMemberMethod(objectTypeInfo, "OnInit", a_object->currentState, functionTypeInfo, function);

		if (!methodFound || function == nullptr || function->GetIsEmpty()) {
			a_object->initialized = true;
			return;
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		auto selfVariable = Variable();
		selfVariable.SetObject(a_object);
		const BSTSmartPointer<IFuncCallQuery> rawFuncCallQuery = BSTSmartPointer(new RawFuncCallQuery(IFuncCallQuery::CallType::kMember, objectTypeInfo, "OnInit", selfVariable, {}));

		BSTSmartPointer<Stack> stack = nullptr;
		BSTSmartPointer<IStackCallbackFunctor> callback = nullptr;
		CreateStack(Stack::StackType::kInitialize, callback, stack);

		bool queuedCall = false;
		if (stack != nullptr) {
			queuedCall = QueueFunctionCall(stack, rawFuncCallQuery);
		}

		if (stack == nullptr || !queuedCall) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Unable to call member function OnInit on object %s due to stack creation failure or queue full, call ignored.", objectTypeInfo->name.c_str());
			CleanupStack(stack);
		}
	}

	bool VirtualMachine::PopNextStackToResume(SuspendedStack& a_suspendedStack) const
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		bool popped = stacksToResume->TryPop(&a_suspendedStack);
		if (popped) {
			return true;
		}

		if (!stacksToResumeOverflow->empty()) {
			// Overstressed -> Pop and return first element. Non-overstressed -> Pop and return last element
			/*
			 * Noting here, most likely reason Skyrim does this is to prevent backlog starvation, staying on the
			 * fast path at the cost of potential stack churning (last stack popped -> fails to resume -> pushed back in non-overflow)
			 * Fast time, but unfair to stacks
			 *
			 * Overstressed -> Pop first element. Fair, prevents backlog starvation but costs real time O(N) to shift the elements
			 */
			if (!overstressed) {
				a_suspendedStack = (*stacksToResumeOverflow)[stacksToResumeOverflow->size() - 1];
				stacksToResumeOverflow->pop_back();
			} else {
				a_suspendedStack = (*stacksToResumeOverflow)[0];
				stacksToResumeOverflow->erase(&(*stacksToResumeOverflow)[0]);
			}

			if (stacksToResumeOverflow->empty()) {
				stacksToResumeOverflow->shrink_to_fit();
			}
			return true;
		}
		return false;
	}

	bool VirtualMachine::AllStacksFrozen() const
	{
		BSSpinLockGuard frozenLockGuard(frozenStacksLock);
		BSSpinLockGuard runningStacksLockGuard(runningStacksLock);
		BSSpinLockGuard suspendStacksLockGuard(suspendQueueLock);
		BSSpinLockGuard funcQueueGuard(funcQueueLock);

		const auto runningStacks = allRunningStacks.size();
		const auto suspendedStacks = stacksToSuspend->numEntries + stacksToSuspendOverflow->size() + stacksToResume->numEntries + stacksToResumeOverflow->size();

		return suspendedStacks + waitingLatentReturns.size() + frozenStacksCount + uiWaitingFunctionMessages >= runningStacks;
	}

	bool VirtualMachine::PopNextFunctionMessage(FunctionMessage& a_functionMessage)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		const auto funcMsgQueuePtr = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
		bool popped = funcMsgQueuePtr->TryPop(&a_functionMessage);

		if (popped) {
			uiWaitingFunctionMessages--;
			return true;
		}

		if (!overflowFuncMsgs.empty()) {
			uiWaitingFunctionMessages--;
			a_functionMessage = overflowFuncMsgs[overflowFuncMsgs.size() - 1];
			overflowFuncMsgs.pop_back();

			if (overflowFuncMsgs.empty()) {
				overflowFuncMsgs.shrink_to_fit();
			}
			return true;
		}
		return false;
	}

	bool VirtualMachine::CreateArrayNoLock(TypeInfo a_elementType, uint32_t a_size, BSTSmartPointer<Array>& a_outArray)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		a_outArray = BSTSmartPointer(new (a_size) Array(a_elementType, a_size));
		arrays.push_back(a_outArray);
		return true;
	}

	bool VirtualMachine::AttemptStackThaw(const BSTSmartPointer<Stack>& a_frozenStack)
	{
		if (a_frozenStack->top == nullptr) {
			return true;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk15);

		auto topSelf = a_frozenStack->top->self;

		bool stackLockClaimed = true;
		if (topSelf.IsObject() && topSelf.GetObject() != nullptr) {
			stackLockClaimed = topSelf.GetObject()->TryLockToStack(a_frozenStack.get());
		}

		if (stackLockClaimed) {
			if (a_frozenStack->owningTasklet == nullptr) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Unable to thaw stack (missing tasklet information)");
			} else {
				a_frozenStack->owningTasklet->resumeReason = RE::BSScript::Internal::CodeTasklet::ResumeReason::kRetryInstruction;

				PushTask(reinterpret_cast<CodeTasklet*>(a_frozenStack->owningTasklet.get()));
			}
		}

		return true;
	}

	void VirtualMachine::CreateStackImpl(VMStackID a_stackID, Stack::StackType a_type, BSTSmartPointer<IStackCallbackFunctor>& a_callbackFunctor, BSTSmartPointer<Stack>& a_outStack)
	{
		BSSpinLockGuard runningStacksLockGuard(runningStacksLock);
		if (allRunningStacks.contains(a_stackID)) {
			// Do not override an existing stack
			return;
		}

		auto stack = BSTSmartPointer(new Stack(memoryPagePolicy, profilePolicy, a_stackID, a_type, a_callbackFunctor));
		a_outStack = stack;

		allRunningStacks.emplace(a_stackID, stack);
	}

	bool VirtualMachine::AttemptObjectReset(BSTSmartPointer<Object>& a_object)
	{
		if (a_object->GetOwningStack() != nullptr) {
			return false;
		}

		BSTScrapHashMap<BSFixedString, Variable> propertyMap {};
		std::uint32_t nonConvertedProperties;
		objectBindPolicy->GetInitialPropertyValues(a_object->handleRef.GetHandle(), a_object->type->name, propertyMap, nonConvertedProperties);

		if (a_object->constructed) {
			a_object->ReleaseProperties();
			a_object->constructed = false;
			a_object->initialized = false;
		}

		a_object->Initialize();
		a_object->remainingPropsToInit = propertyMap.size();

		InitObjectProperties(a_object, propertyMap, false);
		a_object->UnlockPendingReset();
		return true;
	}

	// TODO: Should be more appropriately placed
	static void RegisterVariableStrings(Variable& a_var, IVMSaveLoadInterface* a_saveInterface)
	{
		auto* stringTable = const_cast<WritableStringTable*>(a_saveInterface->GetWritableStringTable2());
		if (a_var.IsObject() || a_var.IsObjectArray()) {
			// class-typed: object or object array, the type word is the ObjectTypeInfo* (bit 0 = array)
			stringTable->RegisterWritableString(a_var.GetType().GetTypeInfo()->name);
		} else if (a_var.IsString()) {
			stringTable->RegisterWritableString(a_var.GetString());
		}
	}

	// sub_141254cc0 - registers a member variable's name and its type's display name ("Form", "Int[]", ...)
	static std::uint64_t RegisterVariableInfoStrings(WritableStringTable* a_stringTable, const BSFixedString& a_name, const TypeInfo& a_type)
	{
		a_stringTable->RegisterWritableString(a_name);

		BSFixedString displayName("");  // original: copy of defaultBSFixedString, the interned empty string
		FormatTypeName(a_type, displayName);  // TypeInfo::GetDisplayName_141253750
		a_stringTable->RegisterWritableString(displayName);
		return 1;
	}

	// TODO: Have in a more appropriate place
	// sub_141253050 - registers an ObjectTypeInfo and its ancestors (until one is already present) in the writable type table,
	// adding each new type's name and strings to the writable string table
	void RegisterTypeHierarchy(BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>** a_typeTable,
		BSTSmartPointer<ObjectTypeInfo>& a_type, IVMSaveLoadInterface* a_saveInterface)
	{
		auto* stringTable = a_saveInterface->GetWritableStringTable();

		BSTSmartPointer<ObjectTypeInfo> current = a_type;
		// TODO: Original logic does `GetOrCreateTypeTable`. Shouldn't be an issue with earlier logic already creating, but still a divergence
		auto*                           typeTable = *a_typeTable;  // WriteableTypeTable::GetOrCreate_141253380

		while (current != nullptr) {
			// insert 0x1254750 + double 0x12554A0 retry == CLIB emplace (find first, grows itself)
			if (!typeTable->emplace(current->name, current).second) {
				break;  // already registered, so its ancestors are too
			}

			stringTable->RegisterWritableString(current->name);

			auto* stringTableLocal = stringTable;  // original passes the address of a local copy of the table pointer
			current->ForEachVariable(ObjectTypeInfo::WalkerMode::SelfOnly, [stringTableLocal](const BSFixedString& a_name, const TypeInfo& a_type) {
				return RegisterVariableInfoStrings(stringTableLocal, a_name, a_type) == 1;  // sub_141254cc0, always 1, so the walk never stops early
			});

			current = current->parentTypeInfo;            // then release the old
		}
	}

	// TODO: Have in a more appropriate place
	// BSScript::Object::SaveStrings_1412337a0 - registers the strings an object holds directly
	static void RegisterObjectStrings(Object* a_object, IVMSaveLoadInterface* a_saveInterface)
	{
		auto* stringTable = const_cast<WritableStringTable*>(a_saveInterface->GetWritableStringTable2());
		stringTable->RegisterWritableString(a_object->currentState);

		RegisterTypeHierarchy(a_saveInterface->GetWritableTypeTable(), a_object->type, a_saveInterface); // CALL(0x1253050, void, const BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>**, BSTSmartPointer<ObjectTypeInfo>*, IVMSaveLoadInterface*)(a_saveInterface->GetWritableTypeTable2(), &a_object->type, a_saveInterface);

		if (!a_object->constructed) {
			return;
		}

		const auto count = a_object->type->GetTotalNumVariables();
		for (std::uint32_t i = 0; i < count; ++i) {
			RegisterVariableStrings(a_object->variables[i], a_saveInterface);
		}
	}

	// TODO: Should likely be part of IFuncCallQuery
	static void RegisterFuncCallQueryStrings(const BSTSmartPointer<IFuncCallQuery>& a_query, IVMSaveLoadInterface* a_saveInterface)
	{
		using CallType = IFuncCallQuery::CallType;

		CallType                        callType = CallType::kMember;
		BSTSmartPointer<ObjectTypeInfo> functionTypeInfo;
		BSFixedString                   name("");  // original: copy of defaultBSFixedString, the interned empty string
		Variable                        object;
		BSScrapArray<Variable>          args;

		auto* stringTable = const_cast<WritableStringTable*>(a_saveInterface->GetWritableStringTable2());
		const bool ok = a_query->GetFunctionCallInfo(callType, functionTypeInfo, name, object, args);

		if (functionTypeInfo) {
			stringTable->RegisterWritableString(functionTypeInfo->name);
		}
		stringTable->RegisterWritableString(name);

		RegisterVariableStrings(object, a_saveInterface); // CALL(0x1236000, void, Variable*, IVMSaveLoadInterface*)(&object, a_saveInterface);  // sub_141236000 - always
		if (ok) {
			for (auto& arg : args) {
				RegisterVariableStrings(arg, a_saveInterface); // 				CALL(0x1236000, void, Variable*, IVMSaveLoadInterface*)(&arg, a_saveInterface);
			}
		}
	}

	// UnlinkedTypes::Function::sub_141283710 - registers every string an unlinked function description carries
	static void RegisterUnlinkedFunctionStrings(UnlinkedTypes::Function* a_function, WritableStringTable* a_stringTable)
	{
		a_stringTable->RegisterWritableString(a_function->returnTypeName);  // RegisterString_141251990 on the first member
		a_stringTable->RegisterWritableString(a_function->docString);

		for (std::uint32_t i = 0; i < a_function->paramNameArray.size(); ++i) {
			a_stringTable->RegisterWritableString(a_function->paramNameArray[i]);
			a_stringTable->RegisterWritableString(a_function->paramTypeArray[i]);
		}

		if (a_function->isNative) {
			return;
		}

		for (std::uint32_t i = 0; i < a_function->localNameArray.size(); ++i) {
			a_stringTable->RegisterWritableString(a_function->localNameArray[i]);
			a_stringTable->RegisterWritableString(a_function->localTypeArray[i]);
		}

		// UnlinkedTypes::(anon)::CollectStringsFunctor : InstructionStream::InstructionFunctor - {vtable, stringTable}

		class CollectStringsFunctor : public UnlinkedTypes::InstructionStream::InstructionFunctor
		{
		public:
			explicit CollectStringsFunctor(WritableStringTable* a_stringTable) : stringTable(a_stringTable) {}
			~CollectStringsFunctor() override = default;

			bool VisitArgument(RE::BSScript::ByteCode::Argument& a_arg) override  // VisitArgument_141285510
			{
				auto arg = reinterpret_cast<ByteCode::Argument*>(&a_arg);
				if (arg->IsIdentifier() || arg->IsString()) {
					stringTable->RegisterWritableString(arg->GetString());
				}
				return true;
			}
			bool VisitInstruction([[maybe_unused]] std::uint32_t opCode, [[maybe_unused]] std::uint32_t info) override
			{
				return true;
			}

			WritableStringTable* stringTable;
		} functor{ a_stringTable };

		a_function->instructionStream.ForEachInstruction(functor); // CALL(0x12817A0, void, UnlinkedTypes::InstructionStream*, CollectStringsFunctor*)(&a_function->instructionStream, &functor);  // sub_1412817a0
	}

	// BSScript::StackFrame::sub_141242cd0 - registers the strings a frame refers to (owner/function/state names, unlinked function metadata, self, frame variables)
	static void RegisterStackFrameStrings(StackFrame* a_frame, IVMSaveLoadInterface* a_saveInterface, VirtualMachine* a_vm)
	{
		auto* stringTable = const_cast<WritableStringTable*>(a_saveInterface->GetWritableStringTable2());

		stringTable->RegisterWritableString(a_frame->owningObjectType->name);
		auto* function = a_frame->owningFunction.get();
		stringTable->RegisterWritableString(function->GetObjectTypeName());
		stringTable->RegisterWritableString(function->GetName());
		if (!function->GetIsStatic()) {
			stringTable->RegisterWritableString(function->GetStateName());
		}

		UnlinkedTypes::Function unlinked;  // original: Function_141246FB0 ctor
		if (GetUnlinkedFunction(&a_frame->owningFunction, &a_frame->owningObjectType, a_vm, &unlinked)) {
			// sub_1412476a0
			RegisterUnlinkedFunctionStrings(&unlinked, stringTable);
		}

		RegisterVariableStrings(a_frame->self, a_saveInterface);

		auto*               stack = a_frame->parent;
		const std::uint32_t pageHint = stack->GetPageForFrame(a_frame);
		for (std::uint32_t i = 0; i < a_frame->size; ++i) {
			RegisterVariableStrings(stack->GetStackFrameVariable(a_frame, i, pageHint), a_saveInterface);
		}
	}

	// BSScript::Stack::sub_141244f60 - registers the strings a stack holds: its return value and every frame's
	static void RegisterStackStrings(Stack* a_stack, IVMSaveLoadInterface* a_saveInterface, VirtualMachine* a_vm)
	{
		RegisterVariableStrings(a_stack->returnValue, a_saveInterface);  // sub_141236000

		for (auto* frame = a_stack->top; frame != nullptr; frame = frame->previousFrame) {
			RegisterStackFrameStrings(frame, a_saveInterface, a_vm); // CALL(0x1242CD0, void, StackFrame*, IVMSaveLoadInterface*, VirtualMachine*)(frame, a_saveInterface, a_vm);  // sub_141242cd0
		}
	}

	// sub_141242060 - registers an array's strings: the element class name (class-typed arrays) and every element's strings
	static void RegisterArrayStrings(Array* a_array, IVMSaveLoadInterface* a_saveInterface)
	{
		// the original normalises class types to kObject / kObjectArray first, only a class element type without the array bit registers its name
		const auto& elementType = a_array->type_info();
		if (elementType.IsObject()) {
			auto* stringTable = const_cast<WritableStringTable*>(a_saveInterface->GetWritableStringTable2());
			stringTable->RegisterWritableString(elementType.GetTypeInfo()->name);
		}

		for (auto& element : *a_array) {
			RegisterVariableStrings(element, a_saveInterface);  // sub_141236000
		}
	}

	static void DestroyWritableTypeTable(BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>*& a_table)
	{
		if (!a_table) {
			return;
		}

		auto* block = reinterpret_cast<std::byte*>(a_table) - 8;
		auto* heap = *reinterpret_cast<ScrapHeap**>(block);  // the prefix, as the original reads it
		std::destroy_at(a_table);                            // releases the entries and their buffer through the map's allocator
		heap->Deallocate(block);
		a_table = nullptr;
	}

	void VirtualMachine::PrepareSaveTables()
	{
		using SuspendQueue = BSTCommonStaticMessageQueue<SuspendedStack, 128>;

		scriptCount = 0;
		arrayCount = 0;
		writableStringTable.Clear();
		if (writeableTypeTable != nullptr) {
			DestroyWritableTypeTable(writeableTypeTable);
		}

		writableStringTable.RegisterWritableString("");

		{
			BSSpinLockGuard guard(typeInfoLock);

			auto* typeTable = GetOrCreateWritableTypeTable();
			typeTable->reserve(objectTypeMap.size());
		}

		// Original passes &this->IVMSaveLoadInterface::vtable to every walker (the interface they use to reach the writable tables)
		IVMSaveLoadInterface* const saveInterface = this;

		const auto visitFuncQuery = [&](const BSTSmartPointer<IFuncCallQuery>& a_query) {
			if (a_query) {
				RegisterFuncCallQueryStrings(a_query, saveInterface); // CALL(0x1286C40, void, IFuncCallQuery*, IVMSaveLoadInterface*)(a_query.get(), saveInterface);
			}
		};

		// Guards release in reverse: running stacks, then attached scripts
		{
			BSSpinLockGuard attachedGuard(attachedScriptsLock);
			BSSpinLockGuard runningGuard(runningStacksLock);

			// sub_14126c240: one count per attached-script element (null pointers still counted)
			std::uint32_t attachedScriptCount = 0;
			for (auto& entry : attachedScripts) {
				for (auto& script : entry.second) {
					++attachedScriptCount;
					if (auto* object = script.get()) {  // get() strips the DiskLoaded flag bit
						RegisterObjectStrings(object,saveInterface);
					}
				}
			}

			for (auto& object : objectsAwaitingCleanup) {
				if (object) {
					RegisterObjectStrings(object.get(), saveInterface);
				}
			}

			for (auto& [id, stack] : allRunningStacks) {
				if (stack) {
					RegisterStackStrings(stack.get(), saveInterface, this); // CALL(0x1244F60, void, Stack*, IVMSaveLoadInterface*, VirtualMachine*)(stack.get(), saveInterface, this);  // sub_141244f60
				}
			}

			scriptCount = attachedScriptCount;
		}

		{
			BSSpinLockGuard arraysGuard(arraysLock);
			ProcessArrayCleanup(0.0f);

			std::uint32_t count = 0;  // the walkers never touch the context's arrayCount
			for (auto& array : arrays) {
				++count;  // null slots are counted
				if (array) {
					RegisterArrayStrings(array.get(), saveInterface);
				}
			}
			arrayCount = count;
		}

		{
			BSSpinLockGuard funcGuard(funcQueueLock);

			auto* queue = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
			{
				MessageQueueLockGuard listGuard(queue->lock);  // released before the overflow array, as in the original
				for (auto* node = queue->head; node != nullptr; node = node->next) {
					visitFuncQuery(reinterpret_cast<FunctionMessage*>(node->elem)->funcQuery);  // every message, no type filter
				}
			}

			for (auto& message : overflowFuncMsgs) {
				visitFuncQuery(message.funcQuery);
			}
		}

		{
			BSSpinLockGuard suspendGuard(suspendQueueLock);

			const auto visitSuspendQueue = [&](SuspendQueue& a_queue, BSTArray<SuspendedStack>& a_overflow) {
				{
					MessageQueueLockGuard queueGuard(a_queue.lock);  // sub_14126B460, callee runs under the queue lock
					auto*                 entries = reinterpret_cast<SuspendedStack*>(a_queue.queueBuffer);
					std::uint32_t         index = a_queue.popIdx;
					for (std::uint32_t remaining = a_queue.numEntries; remaining > 0; --remaining) {
						visitFuncQuery(entries[index].funcCallQuery);
						index = (index + 1) & 0x7f;
					}
				}
				for (auto& suspended : a_overflow) {
					visitFuncQuery(suspended.funcCallQuery);
				}
			};

			visitSuspendQueue(*stacksToSuspend, *stacksToSuspendOverflow);  // suspend first, then resume
			visitSuspendQueue(*stacksToResume, *stacksToResumeOverflow);
		}
	}

	BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>* VirtualMachine::GetOrCreateWritableTypeTable()
	{
		using TypeTable = BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>;
		static_assert(sizeof(TypeTable) == 0x30);

		if (writeableTypeTable != nullptr) {
			return writeableTypeTable;
		}

		// original layout: an 8-byte prefix holding the ScrapHeap* (the game's Clear reads it back to free the block), then the map
		auto* heap = MemoryManager::GetSingleton()->GetThreadScrapHeap();
		auto* block = static_cast<std::byte*>(heap->Allocate(0x38, 0x8));
		*reinterpret_cast<ScrapHeap**>(block) = heap;

		writeableTypeTable = std::construct_at(reinterpret_cast<TypeTable*>(block + 8));
		return writeableTypeTable;
	}

	// closure state of sub_141270710, layout must match the original
	struct AttachedScriptContext
	{
		SaveStorageWrapper*                            wrapper;       // 00
		SkyrimScript::SaveFileHandleReaderWriter*      handleWriter;  // 08
		IObjectHandlePolicy*                           handlePolicy;  // 10
		IVMSaveLoadInterface*                          saveInterface; // 18
		VirtualMachine*                                vm;            // 20
		VMHandle                                       handle;        // 28
		bool                                           ok;            // 30
	};
	static_assert(sizeof(AttachedScriptContext) == 0x38);

	// sub_141270710 - writes one ScriptInstance: object reference, script type name index, handle, DiskLoaded byte
	static bool WriteAttachedScript(AttachedScriptContext* a_context, AttachedScript* a_slot)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		BSFixedString scriptName("");
		std::uint8_t  diskLoaded = 0;
		std::uint64_t objectID = 0;
		if (auto* object = a_slot->get()) {  // get() strips the flag bit
			objectID = a_context->saveInterface->GetObjectSaveID(object);
			diskLoaded = a_slot->DiskLoaded() ? 1 : 0;
			if (const BSTSmartPointer<ObjectTypeInfo> type = object->type) {
				scriptName = type->name;
			}
		}

		if (a_context->ok) {
			a_context->ok = a_context->wrapper->WriteValue(objectID) == ErrorCode::kSuccess; // CALL(0xC38A90, ErrorCode, SaveStorageWrapper*, Object*)(a_context->wrapper, reference) == ErrorCode::kSuccess;  // sub_140c38a90
		}
		if (a_context->ok) {
			a_context->ok = a_context->saveInterface->GetWritableStringTable()->WriteStringIndex(a_context->wrapper, scriptName);  // sub_141251cb0
		}
		if (a_context->ok) {
			a_context->ok = a_context->handleWriter->SaveHandle(a_context->wrapper, a_context->handle);
		}
		if (a_context->ok) {
			a_context->ok = a_context->wrapper->WriteValue(diskLoaded) == ErrorCode::kSuccess;  // inlined Write<u8>, no swap
		}

		if (!a_context->ok) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

			BSFixedString handleName;
			a_context->handlePolicy->ConvertHandleToString(a_context->handle, handleName);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write object table entry for script %s attached to %s to save game", scriptName.c_str(), handleName.c_str());
			a_context->vm->FormatAndPostMessage(message, ErrorLogger::Severity::kError);
		}
		return a_context->ok;
	}

	// sub_14126bb60 - writes the detached objects (awaiting cleanup): save id and script type name index each, stops at the first failure
	bool VirtualMachine::WriteDetachedObjects(SaveStorageWrapper* a_wrapper)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		for (auto& object : objectsAwaitingCleanup) {
			BSFixedString scriptName("");
			std::uint64_t saveID = 0;
			if (auto* current = object.get()) {
				saveID = GetObjectSaveID(current);
				if (const BSTSmartPointer<ObjectTypeInfo> type = current->type) {
					scriptName = type->name;
				}
			}

			const bool ok = a_wrapper->WriteValue(saveID) == ErrorCode::kSuccess && GetWritableStringTable()->WriteStringIndex(a_wrapper, scriptName);
			if (!ok) {
				TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

				char message[0x400];
				std::snprintf(message, sizeof(message), "Failed to write detached object table entry for script %s to save game", scriptName.c_str());
				FormatAndPostMessage(message, Severity::kError);
				return false;
			}
		}
		return true;
	}

	// sub_141265df0 - section 3, part 1: the attached scripts, then the objects awaiting cleanup
	bool VirtualMachine::WriteObjectTable(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const auto fail = [this] {
			FormatAndPostMessage("Unable to write object table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(scriptCount) != ErrorCode::kSuccess) {  // inlined Write<u32> in the original
			return fail();
		}

		IVMSaveLoadInterface* const saveInterface = this;



		bool ok = true;
		for (auto& [handle, scripts] : attachedScripts) {
			AttachedScriptContext context{ a_wrapper, a_handle, handlePolicy, saveInterface, this, handle, true };
			for (auto& script : scripts) {
				if (!WriteAttachedScript(&context, &script) /*CALL(0x1270710, bool, AttachedScriptContext*, AttachedScript*)(&context, &script) */) {  // sub_141270710
					break;
				}
			}

			ok = ok && context.ok;  // the entry's result is the context flag
			if (!ok) {
				break;
			}
		}
		if (!ok) {
			return fail();
		}

		if (a_wrapper->WriteValue(objectsAwaitingCleanup.size()) != ErrorCode::kSuccess) {
			return fail();
		}
		return WriteDetachedObjects(a_wrapper) ? true : fail();
	}
}