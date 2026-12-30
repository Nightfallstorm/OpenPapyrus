#include "VirtualMachine.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "RawFuncCallQuery.h"
#include "reference/BSScript/LinkerProcessor.h"
#include "reference/BSScript/Util.h"
#include "reference/Storage/BSScript/Array.h"
#include "reference/Storage/BSScript/Internal/AttachedScript.h"
#include "reference/Storage/BSScript/Internal/FunctionMessage.h"
#include "reference/Storage/BSScript/Internal/IFuncCallQuery.h"
#include "reference/Storage/BSScript/Internal/SuspendedStack.h"
#include "reference/Storage/BSScript/Object.h"
#include "reference/Storage/BSScript/ReadableStringTable.h"
#include "reference/Storage/BSScript/ReadableTypeTable.h"
#include "reference/Storage/BSScript/Stack.h"
#include "reference/Storage/BSScript/StackFrame.h"
#include "reference/Storage/BSScript/WritableStringTable.h"
#include "reference/Storage/BSScript/WritableTypeTable.h"
#include "reference/TLSTaskFlagGuard.h"

#undef GetObject  // For BSScript::Variable::GetObject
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
				// Move the last entry into the gap like the original, so an erase does not shift the whole list
				auto dead = std::move(a_array[cur]);
				if (cur + 1 < a_array.size()) {
					a_array[cur] = std::move(a_array[a_array.size() - 1]);
				}
				a_array.pop_back();
				dead = nullptr;  // releases the array's reference (original: decrement + free on zero)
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

	/*Noting divergence from original Skyrim. We pass stack and ErrorLogger manually to avoid the logging in `AttemptFunctionCall`
	 * This means each individual argument error is its own full stack error log.
	*/
	bool ValidateSignatureAndFixupNones(const BSTSmartPointer<IFunction>& a_func, BSScrapArray<Variable>& a_args, ErrorLogger* a_errorLogger, const BSTSmartPointer<Stack>& a_stack)
	{
		Source::TLSTaskFlagGuard guard(Source::TLSTaskFlagGuard::unk14);

		const auto expected = a_func->GetParamCount();
		const auto actual = a_args.size();

		if (expected != actual) {
			Source::BSScript::FormatAndPostError(a_errorLogger, a_stack.get(), ErrorLogger::Severity::kError, "Incorrect number of arguments passed. Expected %u, got %u. ", expected, actual);
			return false;
		}

		bool validArgs = true;

		for (std::uint32_t i = 0; i < expected; ++i) {
			BSFixedString paramName;
			TypeInfo      paramType{};
			a_func->GetParam(i, paramName, paramType);

			Variable& arg = a_args[i];

			if (arg.GetType() == paramType) {
				continue;
			}

			if (!arg.IsNoneObject()) {
				// "rax_7 == 0" case, after the array/bit-trick normalization
				Source::BSScript::FormatAndPostError(a_errorLogger, a_stack.get(), ErrorLogger::Severity::kError, "Type mismatch for argument %u. ", i + 1);
				validArgs = false;
			} else if (paramType.GetUnmangledRawType() == TypeInfo::RawType::kObject) {
				a_args[i] = Variable(paramType);
			} else {
				Source::BSScript::FormatAndPostError(a_errorLogger, a_stack.get(), ErrorLogger::Severity::kWarning, "Passing NONE to non-object argument %u. ", i + 1);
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
					found |= ObjectHasPathTo(obj, target, visited, depthBudget, emptyHandle);  // unchanged depth -- matches the disassembly exactly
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

		bool       found = false;
		const auto numVars = a_currentObject->type->GetVariableCount();
		for (auto& var : std::span(a_currentObject->variables, numVars)) {
			switch (var.GetType().GetUnmangledRawType()) {
			case TypeInfo::RawType::kObjectArray:
				if (var.GetArray() != nullptr) {
					auto arr = var.GetArray();
					if (visited.insert(arr.get()).second) {
						found |= ArrayHasPathTo(arr, target, visited, depthBudget - 1, emptyHandle);  // sub_1412425a0
					}
				}
				break;
			case TypeInfo::RawType::kObject:
				if (var.GetObject() != nullptr) {
					auto obj = var.GetObject();
					if (obj == target) {
						found = true;
					} else if (depthBudget != 0 && visited.insert(obj.get()).second) {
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
		const auto numVars = a_object->type->GetVariableCount();
		if (numVars == 0)
			return;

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

	// Extracted helper method
	// Moves a_stack's object lock from a_current to a_next. Either may be null (nothing to release / nothing to take).
	// Returns false if a_next is locked by another stack. As in the original, a_current is already released by then.
	bool ExchangeObjectLock(Stack* a_stack, Object* a_current, Object* a_next)
	{
		if (a_current == a_next) {
			return true;
		}

		if (a_current != nullptr) {
			a_current->UnlockFromStack(a_stack);
		}

		return a_next == nullptr || a_next->TryLockToStack(a_stack);
	}

	// Guarded like the original: a counter already at 0 stays at 0 instead of wrapping the 29-bit field
	void DecrementPropsToInit(Object& a_object)
	{
		if (a_object.remainingPropsToInit != 0) {
			a_object.remainingPropsToInit -= 1;
		}
	}

	// Helper method to enforce pinned copy. An object releasing, in theory, could cascade into modifying `attachedScripts`, but this is not
	// confirmed and requires RE of the handle policy.
	void ReleaseAttachedScriptsNoLock(BSTHashMap<VMHandle, BSTSmallSharedArray<Internal::AttachedScript>>& a_attachedScripts, VMHandle a_handle, bool a_onlyDiskLoaded)
	{
		auto it = a_attachedScripts.find(a_handle);
		if (it == a_attachedScripts.end()) {
			return;
		}

		// Deliberate copy, *not* a reference!
		const auto pinnedScripts = it->second;

		for (auto& script : pinnedScripts) {
			if (script.get() != nullptr && (!a_onlyDiskLoaded || script.DiskLoaded())) {
				script->ReleaseProperties();
			}
		}

		// Re-check the live scripts. If the theory is true, it could be changed by the copy erasing
		// A new iterator: the release may have changed the map, and a BSTHashMap iterator asserts that its end stays the same
		const auto liveIt = a_attachedScripts.find(a_handle);
		if (liveIt == a_attachedScripts.end()) return;

		if (!a_onlyDiskLoaded) {
			// Pinned released everything already, no need to loop
			a_attachedScripts.erase(liveIt); return;
		}

		auto& live = liveIt->second;
		for (const auto& released : pinnedScripts) {
			if (!released.DiskLoaded()) continue;

			for (auto& entry : live) {
				if (entry.get() == released.get()) {
					live.erase(&entry);
					break;
				}
			}
		}
		if (live.empty()) a_attachedScripts.erase(liveIt);
	}
}

namespace
{
	// the engine builds this in a scrap-heap hash map of refcounted 0x28-byte nodes; the port owns them in a plain map
	struct ReloadNode
	{
		RE::BSFixedString        name;      // 08
		std::vector<ReloadNode*> children;  // 10 - append order
	};

	class ReloadListBuilder
	{
		friend class Source::BSScript::Internal::VirtualMachine;

	public:
		ReloadListBuilder(const Source::BSScript::Internal::VirtualMachine& a_vm, const BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>* a_objectMap, const BSTSet<BSFixedString>& a_changedClasses, BSScrapArray<BSFixedString>& a_out) :
			vm(a_vm), objectMap(a_objectMap), changedClasses(a_changedClasses), out(a_out) {}

		// sub_141272100 + sub_141270290 - a node for every loaded type
		void BuildNodeTable()
		{
			for (const auto& [name, type] : *objectMap) {
				GetOrCreateNode(name, type.get());
			}
		}

		// sub_141273ef0
		void VisitClass(const BSFixedString& a_className)
		{
			if (visited.contains(a_className.underlying())) {
				return;
			}

			BSTSmartPointer<ObjectTypeInfo> type = nullptr;
			if (!vm.GetScriptObjectTypeNoLoad1(a_className, type)) {
				return;
			}

			// a changed class with a changed ancestor is handled through that ancestor
			for (auto parent = type->parentTypeInfo; parent != nullptr; parent = parent->parentTypeInfo) {
				if (changedClasses.contains(parent->name)) {
					VisitClass(parent->name);
					return;
				}
			}

			if (const auto* node = FindNode(a_className)) {
				AddNodeAndDescendants(node);
			}
		}

	private:
		[[nodiscard]] ReloadNode* FindNode(const BSFixedString& a_name) const
		{
			const auto it = nodes.find(a_name.underlying());
			return it != nodes.end() ? it->second.get() : nullptr;
		}

		ReloadNode* CreateNode(const BSFixedString& a_name)
		{
			auto  node = std::make_unique<ReloadNode>();
			auto* raw = node.get();
			node->name = a_name;
			nodes[a_name.underlying()] = std::move(node);
			return raw;
		}

		// sub_141270290
		void GetOrCreateNode(const BSFixedString& a_name, const ObjectTypeInfo* a_type)
		{
			if (FindNode(a_name) != nullptr) {
				return;
			}
			LinkToParent(CreateNode(a_name), a_type);
		}

		// sub_141271700
		void LinkToParent(ReloadNode* a_node, const ObjectTypeInfo* a_type)
		{
			const BSTSmartPointer<ObjectTypeInfo> parent = a_type->parentTypeInfo;
			if (parent == nullptr) {
				return;  // a root class
			}

			auto* parentNode = FindNode(parent->name);
			if (parentNode == nullptr) {
				parentNode = CreateNode(parent->name);
				LinkToParent(parentNode, parent.get());
			}
			parentNode->children.push_back(a_node);
		}

		// sub_141271670 - preorder, each name once; children are walked even for an already-visited node
		void AddNodeAndDescendants(const ReloadNode* a_node)
		{
			if (a_node == nullptr) {
				return;
			}
			if (visited.insert(a_node->name.underlying()).second) {
				out.push_back(a_node->name);
			}
			for (const auto* child : a_node->children) {
				AddNodeAndDescendants(child);
			}
		}

		const Source::BSScript::Internal::VirtualMachine&                 vm;
		const BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>* objectMap;
		const BSTSet<BSFixedString>&                                      changedClasses;
		BSScrapArray<BSFixedString>&                                      out;
		std::unordered_map<const char*, std::unique_ptr<ReloadNode>>      nodes;
		std::unordered_set<const char*>                                   visited;
	};
}

namespace Source::BSScript::Internal
{
	VirtualMachine::VirtualMachine(ErrorLogger* a_errorLogger, IMemoryPagePolicy* a_memoryPagePolicy, IObjectHandlePolicy* a_handlePolicy, ObjectBindPolicy* a_objectBindPolicy,
		IFreezeQuery* a_freezeQuery, IStackCallbackSaveInterface* a_stackCallbackSaveInterface, IProfilePolicy* a_profilePolicy, ISavePatcherInterface* a_savePatcherInterface) :
		errorLogger(a_errorLogger), memoryPagePolicy(a_memoryPagePolicy), handlePolicy(a_handlePolicy), objectBindPolicy(a_objectBindPolicy), freezeQuery(a_freezeQuery),
		stackCallbackSaveInterface(a_stackCallbackSaveInterface), profilePolicy(a_profilePolicy), savePatcherInterface(a_savePatcherInterface), linker(LinkerProcessor(errorLogger, &objectTypeMap)), funcMsgQueue(&funcMsgPool)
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

		uiWaitingFunctionMessages = 0;
		overstressed = false;
		initialized = false;
		nextObjectToClean = 0;
		nextArrayToClean = 0;
		scriptCount = 0;
		arrayCount = 0;

		stacksToResume = &suspendQueue1;
		stacksToResumeOverflow = &overflowSuspendArray1;
		stacksToSuspend = &suspendQueue2;
		stacksToSuspendOverflow = &overflowSuspendArray2;

		writableStringTable.indexSize = StringIndexSize::kLarge;  // Table fully 0-initialized, outside of this

		objectBindPolicy->vm = reinterpret_cast<RE::BSScript::IVirtualMachine*>(this);
		objectBindPolicy->bindInterface = static_cast<IVMObjectBindInterface*>(this);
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

			const auto it = allRunningStacks.find(a_stackID);
			if (it != allRunningStacks.end()) {
				foundStack = it->second;
			}
		}

		FormatAndPostError(errorLogger, foundStack.get(), a_severity, "%s", a_str);
	}

	void VirtualMachine::FormatAndPostMessage(const char* a_message, Severity a_severity)
	{
		char message[0x400];
		FormatMessage(a_message, a_severity, message, sizeof(message));  // sub_141241020
		errorLogger->PostMessageBySeverity(message, a_severity);
	}

	void VirtualMachine::Update(float a_budget)
	{
		constexpr float kMessageBudgetFrac = 0.45f;
		constexpr float kResetBudgetFrac = 0.05f;
		constexpr float kArrayCleanupBudgetFrac = 0.05f;
		constexpr float kObjectCleanupBudgetFrac = 0.05f;
		constexpr float kResumeBudgetFrac = 0.40f;

		const float messageBudget = kMessageBudgetFrac * a_budget;
		const float resetBudget = kResetBudgetFrac * a_budget;
		const float arrayCleanupBudget = kArrayCleanupBudgetFrac * a_budget;
		const float objectCleanupBudget = kObjectCleanupBudgetFrac * a_budget;
		const float resumeBudget = kResumeBudgetFrac * a_budget;

		bool shouldSendStatsEvent = false;

		StatsEvent event{};

		{
			BSSpinLockGuard freezeGuard(frozenStacksLock);
			const bool      isFreezingOrFrozen = freezeState == FreezeState::kFreezing || freezeState == FreezeState::kFrozen;

			if (!freezeQuery->GetIsFrozen()) {
				if (isFreezingOrFrozen) {
					errorLogger->PostMessageBySeverity("VM is thawing...", Severity::kInfo);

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
				errorLogger->PostMessageBySeverity("VM is freezing...", Severity::kInfo);
				BSSpinLockGuard runningStacksGuard(runningStacksLock);

				for (const auto& [stackID, stack] : allRunningStacks) {
					stack->freezeState = Stack::FreezeState::kFreezing;
				}

				freezeState = FreezeState::kFreezing;
			} else if (AllStacksFrozen() && freezeState != FreezeState::kFrozen) {
				errorLogger->PostMessageBySeverity("VM is frozen", Severity::kInfo);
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
		BSScrapArray<CodeTasklet*> codeTasklets;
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
		TLSTaskFlagGuard taskFlagGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  typeInfoGuard(typeInfoLock);

		BSFixedString className(a_className ? a_className : "");

		bool alreadyRegistered = false;

		// If className -> TypeID exists, it is already registered even if typeID -> className is not established
		// TODO: Investigate why that is the case after more RE
		if (objectTypeToTypeID.contains(className)) {
			alreadyRegistered = true;
		} else {
			if (typeIDToObjectType.contains(a_typeID)) {
				alreadyRegistered = true;
			} else {
				objectTypeToTypeID.insert({ className, a_typeID });
				typeIDToObjectType.insert({ a_typeID, className });
			}
		}
		return !alreadyRegistered;
	}

	bool VirtualMachine::GetScriptObjectType1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		TLSTaskFlagGuard taskFlagGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  typeInfoGuard(typeInfoLock);

		return GetOrLoadObjectTypeInfoNoLock(a_className, a_outTypeInfoPtr);
	}

	// Weirdly, this one does not have the taskFlag, should investigate
	bool VirtualMachine::GetScriptObjectType2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		a_outTypeInfoPtr = nullptr;
		BSSpinLockGuard typeInfoGuard(typeInfoLock);

		const auto it = typeIDToObjectType.find(a_typeID);
		if (it != typeIDToObjectType.end()) {
			const auto className = it->second;
			GetOrLoadObjectTypeInfoNoLock(className, a_outTypeInfoPtr);
		}

		return a_outTypeInfoPtr != nullptr;
	}

	bool VirtualMachine::GetScriptObjectTypeNoLoad1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const
	{
		TLSTaskFlagGuard taskFlagGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  typeInfoGuard(typeInfoLock);
		return GetObjectTypeInfoNoLock(a_className, a_outTypeInfoPtr);
	}

	// Weirdly, this one does not have the taskFlag, should investigate
	bool VirtualMachine::GetScriptObjectTypeNoLoad2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const
	{
		a_outTypeInfoPtr = nullptr;
		BSSpinLockGuard typeInfoGuard(typeInfoLock);

		const auto it = typeIDToObjectType.find(a_typeID);
		if (it != typeIDToObjectType.end()) {
			const auto className = it->second;
			GetObjectTypeInfoNoLock(className, a_outTypeInfoPtr);
		}

		return a_outTypeInfoPtr != nullptr;
	}

	bool VirtualMachine::GetTypeIDForScriptObject(const BSFixedString& a_className, VMTypeID& a_outTypeID) const
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  typeInfoGuard(typeInfoLock);

		const auto it = objectTypeToTypeID.find(a_className);
		if (it != objectTypeToTypeID.end()) {
			a_outTypeID = it->second;
			return true;
		}

		return false;
	}

	void VirtualMachine::GetScriptObjectsWithATypeID(BSScrapArray<BSFixedString>& a_classes) const
	{
		BSSpinLockGuard guard(typeInfoLock);

		a_classes.clear();
		a_classes.reserve(objectTypeToTypeID.size());

		for (const auto& [className, typeID] : objectTypeToTypeID) {
			a_classes.push_back(className);
		}
	}

	bool VirtualMachine::GetParentNativeType(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		TLSTaskFlagGuard taskFlagGuard(TLSTaskFlagGuard::unk14);
		a_outTypeInfoPtr = nullptr;

		BSSpinLockGuard typeInfoGuard(typeInfoLock);

		BSTSmartPointer<ObjectTypeInfo> typeInfo = nullptr;
		if (!GetOrLoadObjectTypeInfoNoLock(a_className, typeInfo)) {
			return false;
		}

		// The nearest ancestor that is a registered native type, not only the direct parent
		for (auto parent = typeInfo->GetParent(); parent != nullptr; parent = parent->GetParent()) {
			if (objectTypeToTypeID.contains(parent->name)) {
				a_outTypeInfoPtr = BSTSmartPointer(parent);
				return true;
			}
		}
		return false;
	}

	bool VirtualMachine::TypeIsValid(const BSFixedString& a_className)
	{
		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> typeInfo;
		bool                                          resolved = GetScriptObjectType1(a_className, typeInfo);

		if (resolved && typeInfo != nullptr && typeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
			return true;
		}
		return false;
	}

	bool VirtualMachine::ReloadType(const char* a_className)
	{
		BSSpinLockGuard guard(typeInfoLock);
		linker.allowRelinking = true;

		const BSFixedString className = a_className ? a_className : "";

		bool reloadSuccessful = false;
		if (linker.Process(className)) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			const auto       it = objectTypeMap.find(className);
			reloadSuccessful = it != objectTypeMap.end() &&
			                   it->second != nullptr &&
			                   it->second->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid;
		}

		linker.allowRelinking = false;
		return reloadSuccessful;
	}

	void VirtualMachine::TasksToJobs(BSJobs::JobList& a_jobList)
	{
		BSSpinLockGuard guard(funcQueueLock);

		for (const auto& task : vmTasks) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk59);
			auto             jobInstance = BSJobs::JobListLocal::JobInstance();
			jobInstance.func = TaskProcess;
			jobInstance.data = task;
			a_jobList.jobList->jobArray.emplace_back(jobInstance);
		}

		vmTasks.clear();
	}

	void VirtualMachine::CalculateFullReloadList(BSTSet<BSFixedString>& a_changedClasses, BSScrapArray<BSFixedString>& a_reloadList) const
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  typeInfoGuard(typeInfoLock);

		ReloadListBuilder builder(*this, &objectTypeMap, a_changedClasses, a_reloadList);
		builder.BuildNodeTable();

		for (const auto& className : a_changedClasses) {
			builder.VisitClass(className);
		}
	}

	bool VirtualMachine::CreateObject1(const BSFixedString& a_className, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, BSTSmartPointer<Object>& a_result)
	{
		bool created = CreateObjectWithProperties(a_className, a_propertyMap.size(), a_result);
		if (created) {
			created &= InitObjectProperties(a_result, a_propertyMap, 0);
		}

		return created;
	}

	bool VirtualMachine::CreateObject2(const BSFixedString& a_className, BSTSmartPointer<Object>& a_result)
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
		TypeInfo        elementType = a_arrayTypeInfo;
		if (elementType.IsArray()) {
			elementType = elementType.GetElementTypeOfArray();
		}
		return CreateArrayNoLock(elementType, a_size, a_arrayPtr);
	}

	bool VirtualMachine::CreateArray2(const TypeInfo::RawType a_elementTypeID, const BSFixedString& a_className, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr)
	{
		// A class element type is the ObjectTypeInfo pointer itself, every other kind is the raw id.
		// The type holds no reference of its own: objectTypeMap keeps the class alive, as in the original
		TypeInfo elementType(a_elementTypeID);

		if (a_elementTypeID == TypeInfo::RawType::kObject) {
			BSTSmartPointer<ObjectTypeInfo> objectTypeInfo = nullptr;
			if (!GetScriptObjectType1(a_className, objectTypeInfo) || objectTypeInfo == nullptr) {
				return false;
			}
			elementType = TypeInfo(objectTypeInfo->GetRawType());
		}

		BSSpinLockGuard guard(arraysLock);
		return CreateArrayNoLock(elementType, a_size, a_arrayPtr);
	}

	bool VirtualMachine::BindNativeMethod(IFunction* a_nativeFunc)
	{
		TLSTaskFlagGuard      taskGuard(TLSTaskFlagGuard::unk17);
		const BSTSmartPointer nativeFunc(a_nativeFunc);
		auto                  className = nativeFunc->GetObjectTypeName();

		BSSpinLockGuard typeGuard(typeInfoLock);

		BSTSmartPointer<ObjectTypeInfo> typeInfo = nullptr;
		const auto                      it = objectTypeMap.find(className);
		if (it != objectTypeMap.end() && it->second != nullptr) {
			typeInfo = it->second;
		} else {
			auto newTypeInfo = new ObjectTypeInfo(className);
			typeInfo = BSTSmartPointer(newTypeInfo);
			objectTypeMap.insert_or_assign(className, typeInfo);
		}

		return typeInfo->BindNativeFunction(nativeFunc.get(), errorLogger);
	}

	void VirtualMachine::SetCallableFromTasklets1(const char* a_className, const char* a_stateName, const char* a_fnName, bool a_callable)
	{
		const BSFixedString className = a_className ? a_className : "";
		const BSFixedString stateName = a_stateName ? a_stateName : "";
		const BSFixedString functionName = a_fnName ? a_fnName : "";

		BSSpinLockGuard guard(typeInfoLock);
		const auto      it = objectTypeMap.find(className);
		if (it == objectTypeMap.end() || it->second == nullptr) {
			if (stateName.empty()) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Type %s does not exist. Function %s in the empty state will not be flagged as callable from tasklets.", className.c_str(), functionName.c_str());
			} else {
				FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Type %s does not exist. Function %s in state %s will not be flagged as callable from tasklets.", className.c_str(), functionName.c_str(), stateName.c_str());
			}
			return;
		}

		const auto typeInfo = it->second;

		BSTSmartPointer<IFunction> outFunc = nullptr;

		if (!stateName.empty()) {
			bool found = typeInfo->LookupDeclaredMemberFunction(stateName, functionName, outFunc, false);

			if (found && outFunc != nullptr) {
				outFunc->SetCallableFromTasklets(a_callable);
				return;
			}

			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Function %s in state %s on type %s does not exist. Function will not be flagged as callable from tasklets.", functionName.c_str(), stateName.c_str(), className.c_str());
		} else {
			bool found = typeInfo->LookupDeclaredStaticFunction(functionName, outFunc, false);

			if (found && outFunc != nullptr) {
				outFunc->SetCallableFromTasklets(a_callable);
				return;
			}

			found = typeInfo->LookupDeclaredMemberFunction(stateName, functionName, outFunc, false);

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

#ifdef EXCLUSIVE_SKYRIM_VR
	void VirtualMachine::ForEachBoundObjectVR(const VMHandle a_handle, std::function<RE::BSContainer::ForEachResult(RE::BSScript::Object*, bool)> a_functor)
	{
		BSSpinLockGuard guard(attachedScriptsLock);

		const auto it = attachedScripts.find(a_handle);
		if (it == attachedScripts.end()) {
			return;
		}

		const auto& attachedObjects = it->second;

		// A handle with a single script is visited through a pinned copy of its object. The reference keeps it alive, and the visit never touches the array again,
		// so a visitor that binds or unbinds (moving the inline entry or erasing the array) cannot invalidate the loop. The engine does the same
		// for size 1 only; larger arrays are iterated in place, so that part stays as-is
		if (attachedObjects.size() == 1) {
			const BSTSmartPointer pinned(attachedObjects[0].get());
			a_functor(pinned.get(), attachedObjects[0].DiskLoaded());
			return;
		}

		auto result = BSContainer::ForEachResult::kContinue;
		for (const auto& object : attachedObjects) {
			if (result == BSContainer::ForEachResult::kStop) {
				break;
			}
			result = a_functor(object.get(), object.DiskLoaded());
		}
	}
#endif

	void VirtualMachine::ForEachBoundObject(const VMHandle a_handle, IForEachScriptObjectFunctor* a_functor)
	{
		BSSpinLockGuard guard(attachedScriptsLock);

		const auto it = attachedScripts.find(a_handle);
		if (it == attachedScripts.end()) {
			return;
		}

		const auto& attachedObjects = it->second;

		// A handle with a single script is visited through a pinned copy of its object. The reference keeps it alive, and the visit never touches the array again,
		// so a visitor that binds or unbinds (moving the inline entry or erasing the array) cannot invalidate the loop. The engine does the same
		// for size 1 only; larger arrays are iterated in place, so that part stays as-is
		if (attachedObjects.size() == 1) {
			const BSTSmartPointer pinned(attachedObjects[0].get());
			a_functor->Visit(pinned.get(), attachedObjects[0].DiskLoaded());
			return;
		}

		auto result = IForEachScriptObjectFunctor::ForEachResult::kContinue;
		for (const auto& object : attachedObjects) {
			if (result != IForEachScriptObjectFunctor::ForEachResult::kContinue) {
				break;
			}
			result = a_functor->Visit(object.get(), object.DiskLoaded());
		}
	}

#ifdef EXCLUSIVE_SKYRIM_VR
	bool VirtualMachine::ObjectHasMemberMethod(Object* a_object, const BSFixedString& a_fnName)
	{
		const BSTSmartPointer type(a_object->type);
		BSTSmartPointer<ObjectTypeInfo>       foundType;
		BSTSmartPointer<IFunction>            foundFunc;

		return GetMemberMethod(type, a_fnName, a_object->currentState, foundType, foundFunc) && foundFunc != nullptr;
	}
#endif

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
		ReleaseAttachedScriptsNoLock(attachedScripts, a_to, false);

		// Second, extract a_from's scripts and move each handle
		auto it = attachedScripts.find(a_from);
		if (it != attachedScripts.end()) {
			auto attachedScriptsToMove = std::move(it->second);
			for (auto& script : attachedScriptsToMove) {
				if (script.get() != nullptr) {
					script.get()->handleRef.ChangeHandle(a_to);
				}
			}
			attachedScripts.erase(it);
			attachedScripts.emplace(a_to, std::move(attachedScriptsToMove));  // move into the map, not copy
		}
	}

	void VirtualMachine::ResetAllBoundObjects(const VMHandle a_handle)
	{
		if (a_handle == handlePolicy->EmptyHandle()) {
			return;
		}

		BSSpinLockGuard resetGuard(objectResetLock);
		BSSpinLockGuard attachedScriptsGuard(attachedScriptsLock);

		auto it = attachedScripts.find(a_handle);
		if (it != attachedScripts.end()) {
			for (auto& script : it->second) {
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
		auto currentType = a_fromObjPtr->type.get();

		while (currentType != nullptr) {
			if (currentType == a_toTypeInfoPtr.get()) {
				a_toObjPtr = a_fromObjPtr;
				return true;
			}

			currentType = currentType->GetParent();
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
		VMTypeID typeId{ 0 };
		if (GetTypeIDForScriptObject(a_toTypeInfoPtr->name, typeId) && handlePolicy->HandleIsType(typeId, handle)) {
			bool created = CreateObject2(a_toTypeInfoPtr->name, a_toObjPtr);
			if (created && a_toObjPtr != nullptr) {
				objectBindPolicy->BindObject(a_toObjPtr, handle);
				return true;
			}
		}

		return false;
	}

	bool VirtualMachine::SetPropertyValue(BSTSmartPointer<Object>& a_obj, const char* a_propertyName, Variable& a_setVal)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		if (a_obj == nullptr) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, R"(Cannot set property "%s" on a None object.)", a_propertyName);
			return false;
		}

		BSTSmartPointer<ObjectTypeInfo> owningType = nullptr;
		PropertyTypeInfo                propertyInfo{};

		if (a_obj->type == nullptr || !a_obj->type->GetPropertyInfo(a_propertyName, owningType, propertyInfo)) {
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
				BSTSmartPointer         targetType((propertyInfo.type.GetTypeInfo()));
				BSTSmartPointer<Object> castedObject = nullptr;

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
			explicit OneArg(Variable a_var) :
				IFunctionArguments(), setValue(std::move(a_var)) {}

			bool operator()(BSScrapArray<Variable>& a_dst) const override
			{
				a_dst.resize(1);
				a_dst[0] = setValue;
				return true;
			}

			Variable setValue;
		};
		auto                                   args = OneArg(valueToSet);
		BSTSmartPointer<IStackCallbackFunctor> noCallback = nullptr;
		const BSFixedString                    propertyName(a_propertyName ? a_propertyName : "");

		return DispatchPropertyCall(false, a_obj, propertyName, &args, noCallback);
	}

	bool VirtualMachine::GetPropertyValue(BSTSmartPointer<Object>& a_obj, const char* a_propertyName, BSTSmartPointer<IStackCallbackFunctor>& a_callback)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		if (a_obj == nullptr) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, R"(Cannot get property "%s" on a None object.)", a_propertyName);
			return false;
		}

		BSTSmartPointer<ObjectTypeInfo> owningType = nullptr;
		PropertyTypeInfo                propertyInfo{};

		if (a_obj->type == nullptr || !a_obj->type->GetPropertyInfo(a_propertyName, owningType, propertyInfo)) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "%s does not have a property named %s.", a_obj->type->GetName(), a_propertyName);
			return false;
		}

		if (propertyInfo.permissions == PropertyTypeInfo::Permissions::kWriteOnly) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Property %s on object %s is write-only, cannot obtain a value.", a_propertyName, a_obj->type->GetName());
			return false;
		}

		const BSFixedString   propertyName(a_propertyName ? a_propertyName : "");
		ZeroFunctionArguments args;  // the engine's ZeroArguments

		return DispatchPropertyCall(true, a_obj, propertyName, &args, a_callback);
	}

	bool VirtualMachine::GetVariableValue1(const BSTSmartPointer<Object>& a_obj, const std::uint32_t a_index, Variable& a_out) const
	{
		// Set to NONE
		a_out = Variable();

		if (a_obj != nullptr && a_obj->valid) {
			if (a_obj->type != nullptr && a_index < a_obj->type->GetVariableCount()) {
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
			auto            it = attachedScripts.find(a_handle);
			if (it == attachedScripts.end()) {
				return;
			}

			for (const auto& object : it->second) {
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
		BSTSmartPointer<ObjectTypeInfo> type = nullptr;
		if (!GetScriptObjectType1(a_className, type)) {
			return false;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		BSTSmartPointer<IFunction> method = nullptr;

		// NOTE: Skyrim does not check the lookup result or method not being nullptr.
		// This seems like a real oversight/bug, but keeping as-is to match Skyrim
		type->LookupDeclaredStaticFunction(a_fnName, method, true);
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
				a_fnName.c_str(), a_className.c_str());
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
		BSTSmartPointer<IFunction>      method = nullptr;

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

		Variable selfVar{};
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
		bool                    found = FindBoundObject(a_handle, a_className.c_str(), boundObject);

		if (found && boundObject != nullptr) {
			return DispatchMethodCall1(boundObject, a_fnName, a_args, a_result);
		}
		return false;
	}

	// `BSTEventSink_TESTopicInfoEvent_::Handle_140929930` for SE 1.5.97 pulls this type somewhere from SkyrimScript::FragmentSystem
	// Needs reversing
	struct UnboundInfo
	{
		std::uint64_t unknown00;          // 0x00
		BSFixedString className;          // 0x08
		std::uint32_t unk10_00: 3;        // 0x10 0-2
		std::uint32_t propertyCount: 29;  // 0x10 Unconfirmed 3-31, Skyrim simplify shifts away the first 3 bits
	};

	bool VirtualMachine::DispatchUnboundMethodCall(VMHandle a_handle, void* unk, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		const auto unknownUnkType = *reinterpret_cast<UnboundInfo**>(unk);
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
					queuedUnbinds.push_back({ .obj = boundObject, .refCount = 1 });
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

	bool VirtualMachine::IsWaitingOnLatent(const VMStackID a_stackID) const
	{
		BSSpinLockGuard guard(runningStacksLock);
		return waitingLatentReturns.contains(a_stackID);
	}

	void VirtualMachine::ReturnFromLatent(VMStackID a_stackID, const Variable& a_val)
	{
		BSSpinLockGuard guard(runningStacksLock);

		auto it = allRunningStacks.find(a_stackID);
		if (it == allRunningStacks.end()) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Received a latent return for stack %d, but stack is no longer running - ignoring.", a_stackID);
			return;
		}

		const auto stack = it->second;

		// A new iterator, not a reassignment of `it`: the BSTHashMap iterators assert that they stay in one map
		const auto waitingIt = waitingLatentReturns.find(a_stackID);
		if (waitingIt == waitingLatentReturns.end()) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostError(errorLogger, stack.get(), Severity::kError, "Received a latent return for stack %d, but stack is not waiting on a latent - ignoring.", a_stackID);
			return;
		}

		auto waitingStack = waitingIt->second;
		waitingLatentReturns.erase(waitingIt);

		const auto topFrame = stack->top;
		const auto previousFrame = topFrame->previousFrame;

		if (previousFrame != nullptr) {
			// Note: We are assuming that `self` is always an object
			const auto topSelf = topFrame->self.GetObject();
			auto       previousSelf = previousFrame->self.GetObject();

			if (topSelf != nullptr && previousSelf != nullptr && topSelf == previousSelf) {
				topFrame->self = Variable();  // NONE
			}
		}

		stack->state = Stack::State::kRunning;
		stack->returnValue = a_val;

		AttemptFunctionReturn(stack, true, false);
	}

	ErrorLogger*           VirtualMachine::GetErrorLogger() { return errorLogger; }
	IObjectHandlePolicy*   VirtualMachine::GetObjectHandlePolicy1() { return handlePolicy; }
	IObjectHandlePolicy*   VirtualMachine::GetObjectHandlePolicy2() const { return handlePolicy; }
	ObjectBindPolicy*      VirtualMachine::GetObjectBindPolicy1() { return objectBindPolicy; }
	ObjectBindPolicy*      VirtualMachine::GetObjectBindPolicy2() const { return objectBindPolicy; }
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
		if (a_objPtr != nullptr) {
			return a_objPtr->GetHandle();
		}
		return handlePolicy->EmptyHandle();
	}

	bool VirtualMachine::TypeCanBeBound(const BSFixedString& a_className, const VMHandle a_handle)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);

		if (a_handle == handlePolicy->EmptyHandle()) {
			return true;
		}

		BSTSmartPointer<ObjectTypeInfo> objectTypeInfo;

		if (!GetScriptObjectType1(a_className, objectTypeInfo)) {
			return false;
		}

		VMTypeID typeId = 0;
		auto     typeToCheck = objectTypeInfo.get();
		while (typeToCheck != nullptr) {
			if (GetTypeIDForScriptObject(typeToCheck->name, typeId)) {
				return handlePolicy->HandleIsType(typeId, a_handle);
			}
			typeToCheck = typeToCheck->GetParent();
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
		auto typeInfo = a_objPtr->type.get();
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

			typeInfo = typeInfo->GetParent();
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
		BSSpinLockGuard  scriptLock(attachedScriptsLock);

		// First, erase object from existing VMHandle
		const auto currentHandle = a_objPtr->GetHandle();
		auto       it = attachedScripts.find(currentHandle);
		if (it != attachedScripts.end()) {
			auto& currentScripts = it->second;
			for (auto& script : currentScripts) {
				if (script.get() == a_objPtr.get()) {
					currentScripts.erase(&script);
					break;
				}
			}
			if (currentScripts.empty()) {
				attachedScripts.erase(it);
			}
		}

		// Second, get or create the new VMHandle script array. Not a reassignment of `it`: the emplace can rehash, and a BSTHashMap iterator asserts that its end stays the same
		const auto existingIt = attachedScripts.find(a_handle);
		const auto handleIt = existingIt != attachedScripts.end() ? existingIt : attachedScripts.emplace(a_handle, BSTSmallSharedArray<AttachedScript>()).first;

		// Third, push the new object and move handles
		auto& handleScripts = handleIt->second;

		const auto newScript = AttachedScript(a_objPtr, a_diskLoaded);
		handleScripts.push_back(newScript);

		a_objPtr->handleRef.ChangeHandle(a_handle);
	}

	void VirtualMachine::RemoveAllBoundObjects(const VMHandle a_handle)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);
		BSSpinLockGuard  scriptGuard(attachedScriptsLock);

		ReleaseAttachedScriptsNoLock(attachedScripts, a_handle, false);
	}

	void VirtualMachine::RemoveAllDiskLoadedBoundObjects(const VMHandle a_handle)
	{
		BSSpinLockGuard scriptGuard(attachedScriptsLock);
		const auto&     scripts = attachedScripts.find(a_handle);
		if (scripts == attachedScripts.end()) {
			return;
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk18);

		ReleaseAttachedScriptsNoLock(attachedScripts, a_handle, true);
	}

	void VirtualMachine::HandleCObjectDeletion(const VMHandle a_handle)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  scriptGuard(attachedScriptsLock);

		auto it = attachedScripts.find(a_handle);
		if (it == attachedScripts.end()) {
			return;
		}

		const auto emptyHandle = handlePolicy->EmptyHandle();

		const auto& scripts = it->second;
		for (auto& script : scripts) {
			if (script.get() == nullptr) {
				continue;
			}
			// Someone still holding claim to this object, await cleanup
			if (script->handleRef.GetRefCount() > 1) {
				script.get()->handleRef.ChangeHandle(emptyHandle);
				objectsAwaitingCleanup.emplace_back(script.get());
			}
		}

		attachedScripts.erase(it);
	}

	void VirtualMachine::UnbindObject(const BSTSmartPointer<Object>& a_objPtr)
	{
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

		if (const auto it = attachedScripts.find(objHandle); it != attachedScripts.end()) {
			auto& scripts = it->second;
			for (auto& script : scripts) {
				if (script.get() == a_objPtr.get()) {
					scripts.erase(&script);
					break;
				}
			}
			if (scripts.empty()) {
				attachedScripts.erase(it);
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
		bool                                          success = GetScriptObjectType1(a_className, type);

		if (!success) {
			return false;
		}

		a_objPtr = Object::Create(type, handlePolicy, a_numProperties);
		objectBindPolicy->BindObject(a_objPtr, handlePolicy->EmptyHandle());
		a_objPtr->Initialize();

		return true;
	}

	bool VirtualMachine::InitObjectProperties(BSTSmartPointer<Object>& a_objPtr, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, std::uint32_t a_numExtraDecrements)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);

		if (a_objPtr == nullptr) {
			return false;
		}

		const auto type = BSTSmartPointer(a_objPtr->type.get());

		auto self = Variable();
		self.SetObject(a_objPtr);

		// Every property is accounted for exactly once: skipped and directly-set properties decrement `remainingPropsToInit` here,
		// while a queued setter leaves it alone and is decremented when its stack completes
		for (const auto& [propertyName, initialValue] : a_propertyMap) {
			BSTSmartPointer<ObjectTypeInfo> targetTypeinfo = nullptr;
			PropertyTypeInfo                propertyTypeInfo{};

			// Copy in case the initial value has to be cast/coerced into the property's type
			Variable initialPropertyValue = initialValue;

			if (!type->GetPropertyInfo(propertyName.c_str(), targetTypeinfo, propertyTypeInfo)) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "%s does not have a property named %s, property skipped.", type->GetName(), propertyName.c_str());
				DecrementPropsToInit(*a_objPtr);
				continue;
			}

			if (propertyTypeInfo.permissions == PropertyTypeInfo::Permissions::kReadOnly) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "Property %s on object %s is read-only, property skipped.", propertyName.c_str(), type->GetName());
				DecrementPropsToInit(*a_objPtr);
				continue;
			}

			bool typesCompatible = true;

			// Type check similar to other type checks in different vfuncs:
			/*
			 * Identical Types -> Always true
			 * Literals (floats, bools, etc.) -> Not compatible (although casting will coerce it, not the case here)
			 * Objects -> Determined by `CastObject` if castable
			 * Arrays -> Always false, different arrays can't be cast/coerced (No variance)
			 */
			if (propertyTypeInfo.type != initialPropertyValue.GetType()) {
				if (!propertyTypeInfo.type.IsObject() || !initialPropertyValue.IsObject()) {
					typesCompatible = false;
				} else {
					// Attempt cast
					BSTSmartPointer<Object> castResult = nullptr;
					auto                    propertyType = BSTSmartPointer(propertyTypeInfo.type.GetTypeInfo());
					typesCompatible = CastObject(initialPropertyValue.GetObject(), propertyType, castResult);
					if (typesCompatible) {
						initialPropertyValue.SetObject(castResult, propertyType->GetRawType());
					}
				}
			}

			if (!typesCompatible) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "The type of property %s on object %s does not match the passed-in type at creation, property skipped.", propertyName.c_str(), type->GetName());
				DecrementPropsToInit(*a_objPtr);
				continue;
			}

			if (propertyTypeInfo.autoVarIndex != -1) {
				// Auto property: write straight into its backing variable
				if (!a_objPtr->valid) {
					FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Cannot set property %s on object %s because the object is flagged as invalid, property skipped.",
						propertyName.c_str(), type->name.c_str());
				} else {
					a_objPtr->variables[propertyTypeInfo.autoVarIndex] = initialPropertyValue;
				}
				DecrementPropsToInit(*a_objPtr);
				continue;
			}

			// Full property: run its setter on a new stack
			BSScrapArray<Variable> setterArgs;
			setterArgs.push_back(initialPropertyValue);
			auto query = BSTSmartPointer(new RawFuncCallQuery(IFuncCallQuery::CallType::kSetter, type, propertyName, self, setterArgs));

			BSTSmartPointer<IStackCallbackFunctor> noCallback = nullptr;
			BSTSmartPointer<Stack>                 stack;
			CreateStack(Stack::StackType::kPropertyInitialize, noCallback, stack);

			if (stack == nullptr || !QueueFunctionCall(stack, query)) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Unable to call the setter for property %s on object %s due to stack creation failure or queue full, property skipped.",
					propertyName.c_str(), type->name.c_str());
				DecrementPropsToInit(*a_objPtr);
				CleanupStack(stack);
			}
		}

		for (std::uint32_t i = 0; i < a_numExtraDecrements; ++i) {
			DecrementPropsToInit(*a_objPtr);
		}

		if (a_objPtr->remainingPropsToInit == 0) {
			DispatchObjectInit(a_objPtr);
		}

		return true;
	}

	bool VirtualMachine::SaveGame(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool a_bForceResetState)
	{
		constexpr std::uint16_t kSaveVersion = 6;

		// Section 0: header, the original's inlined `Write<u16>` (byte swap, virtual `Write` or the write buffer), which `BSStorage::WriteValue` replicates
		if (a_wrapper->WriteValue(kSaveVersion) != BSStorageDefs::ErrorCode::kSuccess) {
			return false;
		}

		// Section 1: (re)build the writable tables if needed
		if (a_bForceResetState || scriptCount == 0 || arrayCount == 0 ||
			writableStringTable.stringArray == nullptr || writableStringTable.stringArray->count == 0 ||
			writeableTypeTable.typeTable == nullptr || writeableTypeTable.typeTable->empty()) {
			PrepareSaveTables();
		}

		// Section 2: string + type tables
		bool ok = Storage::As<Storage::BSScript::WritableStringTable>(writableStringTable).Write(a_wrapper);
		if (ok) {
			if (!Storage::As<Storage::BSScript::WritableTypeTable>(writeableTypeTable).Write(writableStringTable, a_wrapper)) {
				ok = false;
				errorLogger->PostErrorImpl("Failed to write type table for internal VM save data", Severity::kError);
			}
		} else {
			errorLogger->PostErrorImpl("Failed to write string table for internal VM save data", Severity::kError);
		}

		// Section 3: attached scripts, running stacks, arrays (guards release in reverse: arrays, running, attached)
		{
			BSSpinLockGuard attachedGuard(attachedScriptsLock);
			BSSpinLockGuard runningGuard(runningStacksLock);
			BSSpinLockGuard arraysGuard(arraysLock);

			ok = ok &&
			     WriteObjectTable(a_wrapper, a_handle) &&
			     WriteArrayTable(a_wrapper) &&
			     WriteStackTable(a_wrapper) &&
			     WriteObjects(a_wrapper) &&
			     WriteArrays(a_wrapper) &&
			     WriteStacks(a_wrapper);
		}

		// Section 4: function message queue
		{
			BSSpinLockGuard guard(funcQueueLock);
			ok = ok && WriteFunctionMessages(a_wrapper);
		}

		// Section 5: suspended stacks
		{
			BSSpinLockGuard guard(suspendQueueLock);
			ok = ok && WriteSuspendedStacks(a_wrapper);
		}

		// Section 6: frozen stacks. The original writes the count and then only the head stack's ID (no loop seen in the decompiled code)
		{
			BSSpinLockGuard guard(frozenStacksLock);
			if (ok) {
				ok = a_wrapper->WriteValue<std::uint32_t>(frozenStacksCount) == BSStorageDefs::ErrorCode::kSuccess;
				if (ok && frozenStacksCount > 0) {
					ok = a_wrapper->WriteValue<std::uint32_t>(frozenStacks->stackID) == BSStorageDefs::ErrorCode::kSuccess;
				}
			}
		}

		// Section 7: objects awaiting reset, as a count and then each object's save ID
		{
			BSSpinLockGuard guard(objectResetLock);
			if (ok) {
				ok = a_wrapper->WriteValue<std::uint32_t>(objectsAwaitingReset.size()) == BSStorageDefs::ErrorCode::kSuccess;
			}
			for (std::uint32_t i = 0; ok && i < objectsAwaitingReset.size(); ++i) {
				ok = a_wrapper->WriteValue<std::uint64_t>(GetObjectSaveID(objectsAwaitingReset[i].get())) == BSStorageDefs::ErrorCode::kSuccess;
			}
		}

		// Section 8: queued unbinds, always runs the lock, the write only while everything succeeded
		{
			BSSpinLockGuard guard(queuedUnbindLock);
			if (ok) {
				ok = WriteQueuedUnbinds(a_wrapper);
			}
		}

		return ok;
	}

	bool VirtualMachine::LoadGame(LoadStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool* a_loadOk, bool* a_saveInvalid)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		// Only this version loads, the one SE, AE and VR write. The original also loads older ones, through readers that handle the layouts of the versions
		// before 6 (32 bit handles before 5, no queued unbinds before 4, no arrays before 3, 16 bit string indices before 6)
		constexpr std::uint16_t kSaveVersion = 6;

		const auto context = MakeLoadContext(a_wrapper);

		// The readable tables are cleared on every way out, the invalid and unsupported saves included
		struct ReadableTablesCleanup
		{
			VirtualMachine& target;

			~ReadableTablesCleanup()
			{
				Storage::As<Storage::BSScript::ReadableStringTable>(target.readableStringTable).Clear();
				Storage::As<Storage::BSScript::ReadableTypeTable>(target.readableTypeTable).Destroy();
			}
		};
		const ReadableTablesCleanup tablesCleanup{ *this };

		// Header: the version of the VM save. A failed read leaves it at 0
		saveGameVersion = 0;
		std::uint16_t version = 0;
		const bool    headerRead = a_wrapper->ReadValue(version) == ErrorCode::kSuccess;
		if (headerRead) {
			saveGameVersion = version;
		}

		if (!headerRead || saveGameVersion == 0xFFFF) {
			*a_saveInvalid = true;
			errorLogger->PostErrorImpl("VM tried to load save flagged as invalid. Ignoring load request.", Severity::kError);
			return false;
		}
		*a_saveInvalid = false;

		const std::uint16_t saveVersion = saveGameVersion;
		if (saveVersion > kSaveVersion) {
			char message[0x400];
			std::snprintf(message, sizeof(message), "VM Save file version number is too new. Expected %u or lower, found %u", static_cast<unsigned>(kSaveVersion), static_cast<unsigned>(saveVersion));
			errorLogger->PostErrorImpl(message, Severity::kError);
			return false;
		}
		if (saveVersion < kSaveVersion) {
			char message[0x400];
			std::snprintf(message, sizeof(message), "VM Save file version number is too old. Expected %u, found %u", static_cast<unsigned>(kSaveVersion), static_cast<unsigned>(saveVersion));
			errorLogger->PostErrorImpl(message, Severity::kError);
			return false;
		}

		// Section 1 and 2: string table, then type table. A failure does not end the load, it only keeps the sections below from being read
		bool ok = Storage::As<Storage::BSScript::ReadableStringTable>(readableStringTable).Init(a_wrapper, StringIndexSize::kLarge);
		if (ok) {
			if (!Storage::As<Storage::BSScript::ReadableTypeTable>(readableTypeTable).Read(context)) {
				ok = false;
				errorLogger->PostErrorImpl("Failed to load type table for internal VM save data", Severity::kError);
			}
		} else {
			errorLogger->PostErrorImpl("Failed to load string table for internal VM save data", Severity::kError);
		}

		// The stacks that owned an object awaiting reset when the game was saved, found by `ReadObjects`. Vanilla keeps them in a scrap set
		std::unordered_set<VMStackID> pendingResetOwners;

		// Section 3: attached scripts, running stacks, arrays (guards release in reverse: arrays, running, attached). The tables first, then the data of what they list
		{
			BSSpinLockGuard attachedGuard(attachedScriptsLock);
			BSSpinLockGuard runningGuard(runningStacksLock);
			BSSpinLockGuard arraysGuard(arraysLock);

			std::uint32_t objectCount = 0;
			std::uint32_t arraysCount = 0;
			std::uint32_t stackCount = 0;

			ok = ok &&
			     ReadObjectTable(a_wrapper, a_handle, &objectCount, a_loadOk) &&
			     ReadArrayTable(a_wrapper, &arraysCount, a_loadOk) &&
			     ReadStackTable(a_wrapper, &stackCount, a_loadOk) &&
			     ReadObjects(a_wrapper, objectCount, a_loadOk, pendingResetOwners) &&
			     ReadArrays(a_wrapper, arraysCount, a_loadOk) &&
			     ReadStacks(a_wrapper, stackCount, a_loadOk);
		}

		// Section 4: function message queue
		{
			BSSpinLockGuard guard(funcQueueLock);
			ok = ok && ReadFunctionMessages(a_wrapper, a_loadOk);
		}

		// Section 5: suspended stacks, the ones waiting to be suspended and then the ones waiting to be resumed
		{
			BSSpinLockGuard guard(suspendQueueLock);
			ok = ok &&
			     ReadSuspendedStacks(a_wrapper, stacksToSuspend, stacksToSuspendOverflow, a_loadOk) &&
			     ReadSuspendedStacks(a_wrapper, stacksToResume, stacksToResumeOverflow, a_loadOk);
		}

		// Section 6: frozen stacks. The count and the ID of the head stack only (the others are linked by the stacks themselves)
		{
			BSSpinLockGuard guard(frozenStacksLock);

			std::uint32_t count = 0;
			ok = ok && a_wrapper->ReadValue(count) == ErrorCode::kSuccess;
			if (ok) {
				frozenStacksCount = count;
				if (count > 0) {
					std::uint32_t headID = 0;
					if (a_wrapper->ReadValue(headID) != ErrorCode::kSuccess) {
						ok = false;
					} else {
						const bool found = GetStackByID(headID, frozenStacks);
						*a_loadOk = found && *a_loadOk;
					}
				}
			}
		}

		// Section 7: objects awaiting reset, as a count and then each object's handle
		{
			BSSpinLockGuard guard(objectResetLock);

			std::uint32_t count = 0;
			ok = ok && a_wrapper->ReadValue(count) == ErrorCode::kSuccess;
			for (std::uint32_t index = 0; ok && index < count; ++index) {
				VMHandle handle = 0;
				if (!ReadVMHandle(a_wrapper, handle)) {
					ok = false;
					break;
				}

				BSTSmartPointer<Object> object;
				const bool              found = GetSavedObject(handle, object);
				*a_loadOk = found && *a_loadOk;
				if (object) {
					objectsAwaitingReset.push_back(object);
				}
			}
		}

		// Section 8: queued unbinds
		{
			BSSpinLockGuard guard(queuedUnbindLock);
			ok = ok && ReadQueuedUnbinds(a_wrapper, a_loadOk);
		}

		if (!pendingResetOwners.empty()) {
			SuspendPendingResetOwners(pendingResetOwners);
		}

		return ok;
	}

	void VirtualMachine::MarkSaveInvalid(BSStorage* a_storage)
	{
		// A save version of 0xFFFF is what a load takes as an invalid save. The result of the write is not checked, like the original
		a_storage->WriteValue<std::uint16_t>(0xFFFF);
	}

	std::uint16_t VirtualMachine::GetSaveGameVersion()
	{
		return saveGameVersion;
	}

	void VirtualMachine::CleanupSave()
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		scriptCount = 0;
		arrayCount = 0;
		Storage::As<Storage::BSScript::WritableStringTable>(writableStringTable).Clear();
		Storage::As<Storage::BSScript::WritableTypeTable>(writeableTypeTable).Clear();
	}

	// TODO: Maybe named CleanupLoad?
	void VirtualMachine::CleanupObjects()
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  guard(objectLock);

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
			FunctionMessage emptyFunctionMessage{};
			while (funcMsgQueue.Pop(&emptyFunctionMessage)) {}
			overflowFuncMsgs.clear();
			overflowFuncMsgs.shrink_to_fit();
			uiWaitingFunctionMessages = 0;
		}

		{
			BSSpinLockGuard guard(suspendQueueLock);
			SuspendedStack  emptySuspendStack{};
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
			auto            frozenStack = frozenStacks;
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
			std::vector<VMHandle> handles;
			for (auto& [handle, _] : attachedScripts) {
				handles.push_back(handle);
			}
			for (const auto& handle : handles) {
				ReleaseAttachedScriptsNoLock(attachedScripts, handle, false);
			}

			attachedScripts.clear();

			// In theory, a released object could append more objects to the awaiting cleanup
			// so we must iterate manually assuming the size and iterator could change at any step
			for (std::uint32_t i = 0; i < objectsAwaitingCleanup.size(); i++) {
				const BSTSmartPointer<Object> object = objectsAwaitingCleanup[i];
				if (object != nullptr) {
					object->ReleaseProperties();
				}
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
			// Vanilla iterates by raw index to safely re-check size/pointer each step
			// From current RE knowledge and engine source code, arrays should
			// not be modified as a result of freeing variables here (only `ProcessArrayCleanup` is known to erase in arrays)
			// Just in case, we will also safely re-check
			for (std::uint32_t i = 0; i < arrays.size(); i++) {
				const auto array = arrays[i];
				if (array != nullptr) {
					// TODO: Should this be built into the array?
					for (auto& var : *array) {
						var = Variable(var.GetType());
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

	std::uint64_t VirtualMachine::GetObjectSaveID(Object* a_obj) { return reinterpret_cast<std::uint64_t>(a_obj); }
	void          VirtualMachine::Unk_09() {}  // nullsub
	bool          VirtualMachine::GetSavedObject(VMHandle a_handle, BSTSmartPointer<Object>& a_out)
	{
		BSSpinLockGuard guard(objectLock);
		a_out = nullptr;
		const auto it = objectTable.find(a_handle);
		if (it != objectTable.end()) {
			a_out = it->second;
			return true;
		}
		return false;
	}

	std::uint64_t VirtualMachine::GetArraySaveID(Array* a_array) { return reinterpret_cast<std::uint64_t>(a_array); }
	void          VirtualMachine::Unk_0C() {}  // nullsub
	bool          VirtualMachine::GetSavedArray(const VMHandle a_handle, BSTSmartPointer<Array>& a_out)
	{
		BSSpinLockGuard guard(objectLock);
		a_out = nullptr;
		const auto it = arrayTable.find(a_handle);
		if (it != arrayTable.end()) {
			a_out = it->second;
			return true;
		}
		return false;
	}

	bool VirtualMachine::ReadVMHandle(LoadStorageWrapper* a_wrapper, VMHandle& a_outHandle)
	{
		// Only the 64 bit handles of version 5 and up saves are read. The original reads a 32 bit handle from older saves
		a_outHandle = 0;

		std::uint64_t handle = 0;
		if (a_wrapper->ReadValue(handle) != BSStorageDefs::ErrorCode::kSuccess) {
			return false;
		}
		a_outHandle = handle;
		return true;
	}

	bool VirtualMachine::GetStackByID(const VMStackID a_stackID, BSTSmartPointer<Stack>& a_out)
	{
		BSSpinLockGuard guard(runningStacksLock);
		a_out = nullptr;

		const auto it = allRunningStacks.find(a_stackID);
		if (it != allRunningStacks.end()) {
			a_out = it->second;
			return true;
		}
		return false;
	}

	WritableStringTable*       VirtualMachine::GetWritableStringTable() { return &writableStringTable; }
	const WritableStringTable* VirtualMachine::GetWritableStringTable2() { return GetWritableStringTable(); }
	ReadableStringTable*       VirtualMachine::GetReadableStringTable() { return &readableStringTable; }
	WritableTypeTable*         VirtualMachine::GetWritableTypeTable() { return &writeableTypeTable; }
	const WritableTypeTable*   VirtualMachine::GetWritableTypeTable2() { return &writeableTypeTable; }
	ReadableTypeTable*         VirtualMachine::GetReadableTypeTable() { return &readableTypeTable; }

	bool VirtualMachine::CreateEmptyTasklet(Stack* a_stack, BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>& a_outTasklet)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk15);

		const auto tasklet = reinterpret_cast<RE::BSScript::Internal::CodeTasklet*>(new CodeTasklet(a_stack, this, errorLogger));
		a_outTasklet = BSTSmartPointer(tasklet);
		return true;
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
				DumpStackDebugInfo(a_stack, a_query.get(), errorLogger);  // CALL(REL::VariantID(97754, 104492, 0x129bd90).offset(), void, Stack*, const BSTSmartPointer<IFuncCallQuery>&, ErrorLogger*)(a_stack, a_query, errorLogger);  // Stack::DumpDebugInfo
			}
		};

		// sub_14126b390 followed by the matching overflow array
		const auto dumpSuspendQueue = [&](BSTCommonStaticMessageQueue<SuspendedStack, 128>& a_queue, BSTArray<SuspendedStack>& a_overflow) {
			for (auto& [stack, funcCallQuery] : a_queue.Locked()) {
				dumpIfPending(stack.get(), funcCallQuery);
			}

			for (auto& [stack, funcCallQuery] : a_overflow) {
				dumpIfPending(stack.get(), funcCallQuery);
			}
		};

		{
			BSSpinLockGuard queueGuard(funcQueueLock);

			for (auto& message : funcMsgQueue.Locked()) {
				if (message.type == FunctionMessage::Type::kCall) {
					dumpIfPending(message.stack.get(), message.funcQuery);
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
					PrintStackTrace(stack.get(), errorLogger);  // CALL(REL::VariantID(97753, 104491, 0x129b890).offset(), void, Stack*, ErrorLogger*)(stack.get(), errorLogger);  // PrintStackTrace
				}
			}
		}
	}

	void VirtualMachine::PushTask(CodeTasklet* a_tasklet)
	{
		BSSpinLockGuard funcQueueGuard(funcQueueLock);

		vmTasks.push_back(a_tasklet);
	}

	bool VirtualMachine::QueueFunctionCall(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query)
	{
		if (profilePolicy != nullptr) {
			profilePolicy->StackFramePushQueued(a_stack->stackID, a_stack->frames, a_query);
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		BSSpinLockGuard funcQueueGuard(funcQueueLock);
		FunctionMessage functionMessage{};
		functionMessage.type = FunctionMessage::Type::kCall;
		functionMessage.stack = a_stack;
		functionMessage.funcQuery = a_query;

		bool pushed = funcMsgQueue.Push(&functionMessage);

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
		BSSpinLockGuard  funcQueueGuard(funcQueueLock);

		FunctionMessage functionMessage{};
		functionMessage.type = FunctionMessage::Type::kReturn;
		functionMessage.stack = a_stack;
		functionMessage.funcQuery = nullptr;

		bool pushed = funcMsgQueue.Push(&functionMessage);

		if (!pushed) {
			overflowFuncMsgs.push_back(functionMessage);
		}

		uiWaitingFunctionMessages += 1;
	}

	void VirtualMachine::FreezeStack(const BSTSmartPointer<Stack>& a_stack)
	{
		a_stack->freezeState = Stack::FreezeState::kFrozen;
		BSSpinLockGuard guard(frozenStacksLock);

		a_stack->nextStack = frozenStacks;
		frozenStacks = a_stack;

		frozenStacksCount++;
	}

	void VirtualMachine::SetWaitingForLatent(VMStackID a_stackID)
	{
		BSSpinLockGuard guard(runningStacksLock);

		BSTSmartPointer<Stack> stack;
		if (const auto it = allRunningStacks.find(a_stackID); it != allRunningStacks.end()) {
			stack = it->second;
		}

		if (!stack) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Stack %d is not running but was requested to wait on a latent call - ignoring request", a_stackID);
			return;
		}

		if (stack->state != Stack::State::kRunning) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostError(errorLogger, stack.get(), Severity::kError, "Stack %d is waiting but was requested to wait on a latent call - ignoring request", a_stackID);
			return;
		}

		if (waitingLatentReturns.contains(a_stackID)) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostError(errorLogger, stack.get(), Severity::kError, "Stack is already waiting on a latent call (this should never happen) ignoring latent request");
			return;
		}

		stack->state = Stack::State::kWaitingOnLatentFunction;
		waitingLatentReturns.insert_or_assign(a_stackID, stack);

		// the object this stack locked for the call is released while it waits
		if (stack->top && stack->top->self.IsObject()) {
			if (const auto& object = stack->top->self.GetObject()) {
				object->UnlockFromStack(stack.get());
			}
		}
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

	// TODO: Finish simplifying this spaghetti code. It works as-is currently
	VirtualMachine::FunctionCallStatus VirtualMachine::AttemptFunctionCall(BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query, bool a_callingFromTasklets)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		IFuncCallQuery::CallType                      callType{};
		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectTypeInfo{};
		BSFixedString                                 fnName;
		Variable                                      functionSelf{};
		BSScrapArray<Variable>                        args{};

		// Ends the call: the caller gets None back and the stack returns
		const auto failCall = [&] {
			a_stack->returnValue = Variable();
			return AttemptFunctionReturn(a_stack, false, a_callingFromTasklets) ? FunctionCallStatus::kComplete : FunctionCallStatus::kStalled;
		};
		// ---------------- Guard checks before calling function ------------------------------

		// Check 1: No call information
		if (a_query == nullptr || !a_query->GetFunctionCallInfo(callType, objectTypeInfo, fnName, functionSelf, args)) {
			FormatAndPostError(errorLogger, a_stack, Severity::kError, "Unable to obtain function call information - returning None");
			return failCall();
		}

		// Check 2: Null object on non-static method
		const auto selfIsNull = !functionSelf.IsObject() || functionSelf.GetObject() == nullptr;
		if (callType != IFuncCallQuery::CallType::kStatic && selfIsNull) {
			FormatAndPostError(errorLogger, a_stack, Severity::kError, "Cannot call %s() on a None object, aborting function call", fnName.c_str());
			return failCall();
		}

		// Check 3: Call on invalid object
		if (!selfIsNull && !functionSelf.GetObject()->valid) {
			FormatAndPostError(errorLogger, a_stack, Severity::kError, "%s.%s() being called on an invalid object, aborting function call", objectTypeInfo->GetName(), fnName.c_str());
			return failCall();
		}

		// Check 4: Call on object initializing, but stack is not the initializer
		if (!selfIsNull) {
			auto selfObj = functionSelf.GetObject();

			const auto selfObjConstructed = selfObj->constructed;
			const auto isInitializeStack = a_stack->stackType == Stack::StackType::kInitialize || a_stack->stackType == Stack::StackType::kPropertyInitialize;

			if (!selfObjConstructed || (!selfObj->initialized && !isInitializeStack)) {
				if (!a_callingFromTasklets) {
					a_stack->state = Stack::State::kWaitingOnOtherStackForCall;
					SuspendStack(a_stack, a_query);
					return FunctionCallStatus::kStalled;
				}

				QueueFunctionCall(a_stack, a_query);
				return FunctionCallStatus::kStalled;
			}
		}

		const auto topFrame = a_stack->top;

		const auto topSelfObject = topFrame != nullptr && topFrame->self.IsObject() ? topFrame->self.GetObject() : nullptr;
		const auto functionSelfObject = functionSelf.IsObject() ? functionSelf.GetObject() : nullptr;

		if (!ExchangeObjectLock(a_stack.get(), topSelfObject.get(), functionSelfObject.get())) {
			if (!a_callingFromTasklets) {
				a_stack->state = Stack::State::kWaitingOnOtherStackForCall;
				SuspendStack(a_stack, a_query);
			} else {
				QueueFunctionCall(a_stack, a_query);
			}
			return FunctionCallStatus::kStalled;
		}

		// Gives back only the lock the exchange took. The caller's lock stays released: parked stacks hold none,
		// and the abort path re-takes it via AttemptFunctionReturn
		const auto releaseTakenLock = [&] {
			if (functionSelfObject != nullptr && functionSelfObject != topSelfObject) {
				functionSelfObject->UnlockFromStack(a_stack.get());
			}
		};

		const auto abortCall = [&] {
			releaseTakenLock();
			return failCall();
		};

		BSTSmartPointer<ObjectTypeInfo> targetTypeInfo = nullptr;
		BSTSmartPointer<IFunction>      function = nullptr;
		switch (callType) {
		case IFuncCallQuery::CallType::kMember:
			{
				if (!GetMemberMethod(objectTypeInfo, fnName, functionSelf.GetObject()->currentState, targetTypeInfo, function)) {
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Method %s not found on %s. Aborting call and returning None", fnName.c_str(), objectTypeInfo->GetName());
					return abortCall();
				}
				functionSelf.SetObject(functionSelf.GetObject(), targetTypeInfo->GetRawType());
				break;
			}
		case IFuncCallQuery::CallType::kStatic:
			{
				objectTypeInfo->LookupDeclaredStaticFunction(fnName, function, true);

				if (function == nullptr) {
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Static function %s not found on object %s. Aborting call and returning None", fnName.c_str(), objectTypeInfo->GetName());
					return abortCall();
				}
				break;
			}
		case IFuncCallQuery::CallType::kGetter:
		case IFuncCallQuery::CallType::kSetter:
			{
				PropertyTypeInfo propertyTypeInfo{};
				if (objectTypeInfo == nullptr || !objectTypeInfo->GetPropertyInfo(fnName.c_str(), targetTypeInfo, propertyTypeInfo)) {
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Property %s not found on %s. Aborting call and returning None", fnName.c_str(), objectTypeInfo->GetName());
					return abortCall();
				}
				functionSelf.SetObject(functionSelf.GetObject(), targetTypeInfo->GetRawType());

				if (callType == IFuncCallQuery::CallType::kGetter) {
					propertyTypeInfo.GetGetFunction(function);
				} else {
					propertyTypeInfo.GetSetFunction(function);
				}

				if (function == nullptr) {
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Property %s for property %s not found on %s. Aborting call and returning None",
						callType == IFuncCallQuery::CallType::kGetter ? "getter" : "setter", fnName.c_str(), objectTypeInfo->GetName());

					return abortCall();
				}
				break;
			}
		default:
			{
				break;
			}
		}

		const bool functionCallableFromTasklets = function->CanBeCalledFromTasklets();

		if (!a_callingFromTasklets || functionCallableFromTasklets) {
			if (!ValidateSignatureAndFixupNones(function, args, errorLogger, a_stack)) {
				return abortCall();
			}

			switch (a_stack->PushFrame(function, objectTypeInfo, functionSelf, args)) {
			case IMemoryPagePolicy::AllocationStatus::kSuccess:
				{
					switch (function->Call(a_stack, errorLogger, reinterpret_cast<RE::BSScript::Internal::VirtualMachine*>(this), a_callingFromTasklets)) {
					case IFunction::CallResult::kCompleted:
						{
							if (AttemptFunctionReturn(a_stack, true, a_callingFromTasklets)) {
								return FunctionCallStatus::kComplete;
							}
							return FunctionCallStatus::kStalled;
						}

					case IFunction::CallResult::kSetupForVM:
						{
							return FunctionCallStatus::kRunning;
						}

					case IFunction::CallResult::kInProgress:
						{
							return FunctionCallStatus::kStalled;
						}
					case IFunction::CallResult::kFailedRetry:
						{
							a_stack->PopFrame();
							releaseTakenLock();
							a_stack->state = Stack::State::kRetryCall;
							SuspendStack(a_stack, a_query);
							return FunctionCallStatus::kStalled;
						}
					case IFunction::CallResult::kFailedAbort:
						{
							a_stack->PopFrame();
							return abortCall();
						}
					default:
						{
							stl::report_and_fail("Unexpected call result");
						}
					}
				}
			case IMemoryPagePolicy::AllocationStatus::kFailed:
				{
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Unable to push new stack frame to call %s.%s()", objectTypeInfo->GetName(), fnName.c_str());
					return abortCall();
				}
			case IMemoryPagePolicy::AllocationStatus::kOutOfMemory:
				{
					a_stack->state = Stack::State::kWaitingOnMemory;
					releaseTakenLock();
					SuspendStack(a_stack, a_query);
					return FunctionCallStatus::kStalled;
				}
			default:
				{
					stl::report_and_fail("Unexpected allocation status result");
				}
			}
		}

		QueueFunctionCall(a_stack, a_query);
		return FunctionCallStatus::kStalled;
	}

	bool VirtualMachine::AttemptFunctionReturn(const BSTSmartPointer<Stack>& a_stack, bool a_frameCompleted, bool a_callingFromTasklets)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		const auto top = a_frameCompleted ? a_stack->top : nullptr;
		const auto topSelfObj = top != nullptr && top->self.IsObject() ? top->self.GetObject() : nullptr;

		const auto stackFrame = a_frameCompleted ? top->previousFrame : a_stack->top;
		const auto stackFrameSelfObj = stackFrame != nullptr && stackFrame->self.IsObject() ? stackFrame->self.GetObject() : nullptr;

		// Pops the finished frame, then either resumes the caller or, with no frames left, completes the stack
		const auto popAndResume = [&] {
			if (a_frameCompleted) {
				a_stack->PopFrame();
			}

			if (a_stack->frames != 0) {
				const auto owningTasklet = BSTSmartPointer(reinterpret_cast<CodeTasklet*>(a_stack->owningTasklet.get()));
				if (owningTasklet == nullptr) {
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Unable to resume function (missing tasklet information) - returning None");
					a_stack->returnValue = Variable();
					QueueReturn(a_stack);
					return false;
				}
				if (a_callingFromTasklets) {
					return true;  // the calling tasklet keeps running
				}
				owningTasklet->resumeReason = CodeTasklet::ResumeReason::kFunctionReturn;
				PushTask(owningTasklet.get());
				return false;
			}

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
					topSelfObj->remainingPropsToInit--;
					if (topSelfObj->remainingPropsToInit == 0) {
						DispatchObjectInit(topSelfObj);
					}
				}
			}
			return false;
		};

		// The return can't go ahead yet: queue it from a tasklet, otherwise park the stack for the VM to retry
		const auto deferReturn = [&]() {
			if (a_callingFromTasklets) {
				QueueReturn(a_stack);
			} else {
				a_stack->state = a_frameCompleted ? Stack::State::kWaitingOnOtherStackForReturn : Stack::State::kWaitingOnOtherStackForReturnNoPop;
				SuspendStack(a_stack, nullptr);
			}
			return false;
		};

		const bool callerReady = stackFrameSelfObj == nullptr || stackFrameSelfObj->initialized ||
		                         a_stack->stackType == Stack::StackType::kInitialize || a_stack->stackType == Stack::StackType::kPropertyInitialize;

		if (callerReady && ExchangeObjectLock(a_stack.get(), topSelfObj.get(), stackFrameSelfObj.get())) {
			return popAndResume();
		}
		return deferReturn();
	}

	void VirtualMachine::ProcessResetQueue(float a_budgetMS)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  guard(objectResetLock);

		const auto totalBudgetMicroseconds = static_cast<long long>(a_budgetMS * 1000);  // budget in microseconds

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
		const auto       totalBudgetMicroseconds = static_cast<long long>(a_budgetMS * 1000);  // budget in microseconds
		const auto       startTime = std::chrono::steady_clock::now();

		{
			BSSpinLockGuard guard(runningStacksLock);
			a_outRunningStacksCount = allRunningStacks.size();
		}

		{
			BSSpinLockGuard guard(funcQueueLock);
			a_outFunctionMsgCount = uiWaitingFunctionMessages;
		}

		long long       microSecondsElapsed = 0;
		FunctionMessage message;
		while (microSecondsElapsed < totalBudgetMicroseconds) {
			bool popped;
			{
				BSSpinLockGuard guard(funcQueueLock);
				popped = PopNextFunctionMessage(message);
			}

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
						this->frozenStacks = nextStack;  // no failed predecessor: this stack is the head
					} else {
						lastFrozenStack->nextStack = nextStack;  // stack1 -> thawed -> stack3 becomes stack1 -> stack3
					}
					currentStack->nextStack = nullptr;  // thawed stack no longer part of the chain
					currentStack = nextStack;
					frozenStacksCount--;
				}

				// Strict compare, like the original: exactly-on-budget still continues
				if (elapsedMicroseconds() > totalBudgetMicroseconds) {
					break;
				}
			}
		}

		SuspendedStack suspendedStack{};
		// Overstressed ignores the budget; otherwise the timer is re-read here rather than reusing the frozen walk's result
		bool continueProcessing = overstressed || elapsedMicroseconds() <= totalBudgetMicroseconds;

		{
			BSSpinLockGuard guard(suspendQueueLock);
			a_suspendedStacksCount = stacksToSuspendOverflow->size() + stacksToSuspend->size() + stacksToResume->size() + stacksToResumeOverflow->size();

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
			if (!overstressed || stacksToResume->size() == 0) {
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

	// NOTE: Called by `CleanupObjects` TODO: Should be CleanupLoad
	void VirtualMachine::ProcessArrayCleanup(float a_budgetMS)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  guard(arraysLock);

		RoundRobinCleanup(a_budgetMS, arrays, nextArrayToClean, [](const BSTSmartPointer<Array>& a_array) {
			return a_array == nullptr || a_array->GetRefCount() == 1;
		});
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
			return a_object->handleRef.GetRefCount() <= 1;
		});
	}

	bool VirtualMachine::GetObjectTypeInfoNoLock(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfo) const
	{
		a_outTypeInfo = nullptr;

		if (const auto it = objectTypeMap.find(a_className); it != objectTypeMap.end()) {
			a_outTypeInfo = it->second;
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

		if (const auto it = objectTypeMap.find(a_className); it != objectTypeMap.end()) {
			a_outTypeInfo = it->second;
		}

		if (a_outTypeInfo != nullptr && (a_outTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid || a_outTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedInvalid)) {
			return true;
		}

		linker.allowRelinking = false;
		if (linker.Process(a_className)) {
			const auto it = objectTypeMap.find(a_className);
			if (it != objectTypeMap.end()) {
				a_outTypeInfo = it->second;
				if (a_outTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
					return true;
				}
			}
		}

		a_outTypeInfo = nullptr;
		return false;
	}

	bool VirtualMachine::AttemptObjectReset(BSTSmartPointer<Object>& a_object)
	{
		if (a_object->GetOwningStack() != nullptr) {
			return false;
		}

		BSTScrapHashMap<BSFixedString, Variable> propertyMap{};
		std::uint32_t                            nonConvertedProperties;
		objectBindPolicy->GetInitialPropertyValues(a_object->handleRef.GetHandle(), a_object->type->name, propertyMap, nonConvertedProperties);

		if (a_object->constructed) {
			a_object->ReleaseProperties();
			a_object->constructed = false;
			a_object->initialized = false;
		}

		a_object->Initialize();
		a_object->remainingPropsToInit = propertyMap.size();

		InitObjectProperties(a_object, propertyMap, 0);
		a_object->UnlockPendingReset();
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

	void VirtualMachine::SuspendStack(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query) const
	{
		BSSpinLockGuard suspendGuard(suspendQueueLock);
		auto            suspendedStack = SuspendedStack{ .stack = a_stack, .funcCallQuery = a_query };
		const bool      pushed = stacksToSuspend->Push(&suspendedStack);
		if (!pushed) {
			stacksToSuspendOverflow->push_back(suspendedStack);
		}
	}

	bool VirtualMachine::PopNextStackToResume(SuspendedStack& a_suspendedStack) const
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		if (stacksToResume->TryPop(&a_suspendedStack)) {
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

	void VirtualMachine::CleanupStack(const BSTSmartPointer<Stack>& a_stack)
	{
		if (a_stack == nullptr) {
			return;
		}

		BSSpinLockGuard runningStacksGuard(runningStacksLock);

		const auto it = allRunningStacks.find(a_stack->stackID);
		if (it == allRunningStacks.end()) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "warning: stack id %d has already been cleaned up - ignoring cleanup request", a_stack->stackID);
		} else {
			allRunningStacks.erase(it);
		}
	}

	void VirtualMachine::DispatchObjectInit(const BSTSmartPointer<Object>& a_object)
	{
		const auto                      objectTypeInfo = BSTSmartPointer(a_object->type.get());
		BSTSmartPointer<ObjectTypeInfo> functionTypeInfo = nullptr;
		BSTSmartPointer<IFunction>      function = nullptr;
		bool                            methodFound = GetMemberMethod(objectTypeInfo, "OnInit", a_object->currentState, functionTypeInfo, function);

		if (!methodFound || function == nullptr || function->GetIsEmpty()) {
			a_object->initialized = true;
			return;
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		auto selfVariable = Variable();
		selfVariable.SetObject(a_object);
		const BSTSmartPointer<IFuncCallQuery> rawFuncCallQuery = BSTSmartPointer(new RawFuncCallQuery(IFuncCallQuery::CallType::kMember, objectTypeInfo, "OnInit", selfVariable, {}));

		BSTSmartPointer<Stack>                 stack = nullptr;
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

	bool VirtualMachine::CreateArrayNoLock(TypeInfo a_elementType, uint32_t a_size, BSTSmartPointer<Array>& a_outArray)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		a_outArray = BSTSmartPointer(new (a_size) Array(a_elementType, a_size));
		arrays.push_back(a_outArray);
		return true;
	}

	bool VirtualMachine::AllStacksFrozen() const
	{
		BSSpinLockGuard frozenLockGuard(frozenStacksLock);
		BSSpinLockGuard runningStacksLockGuard(runningStacksLock);
		BSSpinLockGuard suspendStacksLockGuard(suspendQueueLock);
		BSSpinLockGuard funcQueueGuard(funcQueueLock);

		const auto runningStacks = allRunningStacks.size();
		const auto suspendedStacks = stacksToSuspend->size() + stacksToSuspendOverflow->size() + stacksToResume->size() + stacksToResumeOverflow->size();

		return suspendedStacks + waitingLatentReturns.size() + frozenStacksCount + uiWaitingFunctionMessages >= runningStacks;
	}

	bool VirtualMachine::PopNextFunctionMessage(FunctionMessage& a_functionMessage)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		if (funcMsgQueue.TryPop(&a_functionMessage)) {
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

	bool VirtualMachine::FindBoundObjectNoLock(VMHandle a_handle, const char* a_className, BSTSmartPointer<Object>& a_result, bool requireExactMatch) const
	{
		a_result = nullptr;
		auto it = attachedScripts.find(a_handle);
		if (it == attachedScripts.end()) {
			return false;
		}

		const auto attachedScriptObjects = &it->second;

		const BSFixedString className = a_className ? a_className : "";
		for (const auto& scriptObject : *attachedScriptObjects) {
			if (scriptObject.get() == nullptr) {
				continue;
			}
			auto typeInfo = scriptObject->type.get();
			while (typeInfo != nullptr) {
				if (typeInfo->name == className) {
					a_result = BSTSmartPointer(scriptObject.get());
					return true;
				}

				typeInfo = typeInfo->GetParent();
				if (requireExactMatch) {
					// Exact match does not walk the parent chain
					typeInfo = nullptr;
				}
			}
		}

		return false;
	}

	// sub_1412654e0: shared body of GetPropertyValue / SetPropertyValue
	bool VirtualMachine::DispatchPropertyCall(bool a_isGetter, BSTSmartPointer<Object>& a_obj, const BSFixedString& a_propertyName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_callback)
	{
		if (a_obj == nullptr) {
			return false;
		}

		const auto type = a_obj->type;

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		BSScrapArray<Variable> argsArray;

		if (!a_args->operator()(argsArray)) {
			return false;
		}

		Variable selfVar{};
		selfVar.SetObject(a_obj);
		const auto callType = a_isGetter ? IFuncCallQuery::CallType::kGetter : IFuncCallQuery::CallType::kSetter;
		auto       query = BSTSmartPointer(new RawFuncCallQuery(callType, type, a_propertyName, selfVar, argsArray));

		BSTSmartPointer<Stack> stack = nullptr;
		CreateStack(Stack::StackType::kNormal, a_callback, stack);

		const bool queued = stack != nullptr && QueueFunctionCall(stack, query);

		if (!queued) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Unable to call %s on property %s on object %s due to stack creation failure or queue full, call ignored.",
				a_isGetter ? "getter" : "setter", a_propertyName.c_str(), type->name.c_str());
			CleanupStack(stack);
			return false;
		}
		return true;
	}

	bool VirtualMachine::GetMemberMethod(const BSTSmartPointer<ObjectTypeInfo>& a_objectType, const BSFixedString& a_fnName, const BSFixedString& a_stateName, BSTSmartPointer<ObjectTypeInfo>& a_outType, BSTSmartPointer<IFunction>& a_outFunc)
	{
		// Locate member method through the parent chain, falling back to empty state if no state-specific variant found

		if (a_objectType == nullptr) {
			return false;
		}

		auto* currentObjectType = a_objectType.get();
		while (currentObjectType != nullptr) {
			currentObjectType->LookupDeclaredMemberFunction(a_stateName, a_fnName, a_outFunc, true);
			if (a_outFunc != nullptr) {
				a_outType = BSTSmartPointer(currentObjectType);
				return true;
			}

			currentObjectType = currentObjectType->GetParent();
		}

		// If no function for the specific state found, retry with default state
		if (!a_stateName.empty()) {
			return GetMemberMethod(a_objectType, a_fnName, "", a_outType, a_outFunc);
		}

		return false;
	}

	void VirtualMachine::PrepareSaveTables()
	{
		scriptCount = 0;
		arrayCount = 0;
		auto& stringTable = Storage::As<Storage::BSScript::WritableStringTable>(writableStringTable);
		auto& typeTable = Storage::As<Storage::BSScript::WritableTypeTable>(writeableTypeTable);

		stringTable.Clear();
		typeTable.Clear();

		stringTable.RegisterString(BSFixedString(""));

		{
			BSSpinLockGuard guard(typeInfoLock);
			typeTable.GetOrCreate()->reserve(objectTypeMap.size());
		}

		const auto registerObject = [&](Object* a_object) {
			Storage::As<Storage::BSScript::Object>(*a_object).RegisterStrings(writableStringTable, writeableTypeTable);
		};

		const auto registerFuncQuery = [&](const BSTSmartPointer<IFuncCallQuery>& a_query) {
			if (a_query) {
				Storage::As<Storage::BSScript::Internal::IFuncCallQuery>(*a_query).RegisterStrings(writableStringTable);
			}
		};

		// Guards release in reverse: running stacks, then attached scripts
		{
			BSSpinLockGuard attachedGuard(attachedScriptsLock);
			BSSpinLockGuard runningGuard(runningStacksLock);

			// One count per attached script element, null ones included
			std::uint32_t attachedScriptCount = 0;
			for (auto& entry : attachedScripts) {
				for (auto& script : entry.second) {
					++attachedScriptCount;
					if (auto* object = script.get()) {  // get() strips the DiskLoaded flag
						registerObject(object);
					}
				}
			}

			for (auto& object : objectsAwaitingCleanup) {
				if (object) {
					registerObject(object.get());
				}
			}

			for (auto& [stackID, stack] : allRunningStacks) {
				if (stack) {
					Storage::As<Storage::BSScript::Stack>(*stack).RegisterStrings(writableStringTable, errorLogger);
				}
			}

			scriptCount = attachedScriptCount;
		}

		{
			BSSpinLockGuard arraysGuard(arraysLock);
			ProcessArrayCleanup(0.0f);  // Budget 0 is a full lap

			std::uint32_t count = 0;  // Null slots are counted
			for (auto& array : arrays) {
				++count;
				if (array) {
					Storage::As<Storage::BSScript::Array>(*array).RegisterStrings(writableStringTable);
				}
			}
			arrayCount = count;
		}

		{
			BSSpinLockGuard funcGuard(funcQueueLock);

			// Every queued message, no type filter. The queue's own lock is held for the list and released before the overflow array, like the original
			for (auto& message : funcMsgQueue.Locked()) {
				registerFuncQuery(message.funcQuery);
			}
			for (auto& message : overflowFuncMsgs) {
				registerFuncQuery(message.funcQuery);
			}
		}

		{
			BSSpinLockGuard suspendGuard(suspendQueueLock);

			// Suspend queue first, then resume
			for (auto& suspended : stacksToSuspend->Locked()) {
				registerFuncQuery(suspended.funcCallQuery);
			}
			for (auto& suspended : *stacksToSuspendOverflow) {
				registerFuncQuery(suspended.funcCallQuery);
			}
			for (auto& suspended : stacksToResume->Locked()) {
				registerFuncQuery(suspended.funcCallQuery);
			}
			for (auto& suspended : *stacksToResumeOverflow) {
				registerFuncQuery(suspended.funcCallQuery);
			}
		}
	}

	Storage::SaveContext VirtualMachine::MakeSaveContext(SaveStorageWrapper* a_wrapper)
	{
		return { a_wrapper, &writableStringTable, static_cast<IVMSaveLoadInterface*>(this), errorLogger, handlePolicy };
	}

	// ------------------------------- Save: section 3 -------------------------------
	// See `Storage` for the items
	bool VirtualMachine::WriteObjectTable(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle)
	{
		const auto fail = [this] {
			FormatAndPostMessage("Unable to write object table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(scriptCount) != BSStorageDefs::ErrorCode::kSuccess) {
			return fail();
		}

		const auto context = MakeSaveContext(a_wrapper);

		// The scripts of every handle, a handle's entry stops at its first failure
		bool ok = true;
		for (auto& [handle, scripts] : attachedScripts) {
			bool entryOk = true;
			for (auto& script : scripts) {
				if (!Storage::As<Storage::BSScript::Internal::AttachedScript>(script).Write(context, a_handle, handle)) {
					entryOk = false;
					break;
				}
			}

			ok = ok && entryOk;
			if (!ok) {
				break;
			}
		}
		if (!ok) {
			return fail();
		}

		// Then the detached objects
		if (a_wrapper->WriteValue<std::uint32_t>(objectsAwaitingCleanup.size()) != BSStorageDefs::ErrorCode::kSuccess) {
			return fail();
		}
		for (auto& object : objectsAwaitingCleanup) {
			if (!Storage::BSScript::Object::WriteDetached(context, object.get())) {
				return fail();
			}
		}
		return true;
	}

	bool VirtualMachine::WriteArrayTable(SaveStorageWrapper* a_wrapper)
	{
		const auto fail = [this] {
			FormatAndPostMessage("Unable to write array table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(arrayCount) != BSStorageDefs::ErrorCode::kSuccess) {
			return fail();
		}

		const auto context = MakeSaveContext(a_wrapper);
		for (auto& array : arrays) {
			if (!Storage::BSScript::Array::WriteInfo(context, array.get())) {
				return fail();
			}
		}
		return true;
	}

	bool VirtualMachine::WriteStackTable(SaveStorageWrapper* a_wrapper)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const auto fail = [this] {
			FormatAndPostMessage("Unable to write stack table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(nextStackID) != ErrorCode::kSuccess ||
			a_wrapper->WriteValue<std::uint32_t>(allRunningStacks.size()) != ErrorCode::kSuccess) {
			return fail();
		}

		const auto context = MakeSaveContext(a_wrapper);
		for (const auto& [stackID, stack] : allRunningStacks) {
			if (!Storage::BSScript::Stack::WriteTableEntry(context, stackID, IsWaitingOnLatent(stackID))) {
				return fail();  // The entry posted its own message first, like the original
			}
		}
		return true;
	}

	bool VirtualMachine::WriteObjects(SaveStorageWrapper* a_wrapper)
	{
		const auto fail = [this] {
			FormatAndPostMessage("Unable to write objects to save game", Severity::kError);
			return false;
		};

		const auto context = MakeSaveContext(a_wrapper);

		// Every attached script, a handle's entry stops at its first failure
		bool ok = true;
		for (auto& [handle, scripts] : attachedScripts) {
			bool entryOk = true;
			for (auto& script : scripts) {
				if (!Storage::BSScript::Object::Write(context, handle, script.get())) {
					entryOk = false;
					break;
				}
			}

			ok = ok && entryOk;
			if (!ok) {
				break;
			}
		}
		if (!ok) {
			return fail();
		}

		// Then every detached object, which belongs to no handle
		const auto emptyHandle = handlePolicy->EmptyHandle();
		for (auto& object : objectsAwaitingCleanup) {
			if (!Storage::BSScript::Object::Write(context, emptyHandle, object.get())) {
				return fail();
			}
		}
		return true;
	}

	bool VirtualMachine::WriteArrays(SaveStorageWrapper* a_wrapper)
	{
		const auto context = MakeSaveContext(a_wrapper);
		for (auto& array : arrays) {
			if (!Storage::BSScript::Array::Write(context, array.get())) {
				FormatAndPostMessage("Unable to write arrays to save game", Severity::kError);
				return false;
			}
		}
		return true;
	}

	bool VirtualMachine::WriteStacks(SaveStorageWrapper* a_wrapper)
	{
		const auto context = MakeSaveContext(a_wrapper);
		for (auto& [stackID, stack] : allRunningStacks) {
			if (!Storage::BSScript::Stack::Write(context, stackID, stack.get(), stackCallbackSaveInterface)) {
				FormatAndPostMessage("Unable to write stacks to save game", Severity::kError);
				return false;
			}
		}
		return true;
	}

	// ------------------------------- Save: sections 4 and 5 -------------------------------
	// See `Storage` for the items
	bool VirtualMachine::WriteFunctionMessages(SaveStorageWrapper* a_wrapper)
	{
		if (a_wrapper->WriteValue(uiWaitingFunctionMessages) != BSStorageDefs::ErrorCode::kSuccess) {
			return false;  // No message, like the original
		}

		const auto context = MakeSaveContext(a_wrapper);

		// The queued messages (the queue's own lock is held for the list and released before the overflow array), stopping at the first failure
		bool ok = true;
		for (auto& message : funcMsgQueue.Locked()) {
			ok = Storage::As<Storage::BSScript::Internal::FunctionMessage>(message).Write(context);
			if (!ok) {
				break;
			}
		}
		for (auto& message : overflowFuncMsgs) {
			if (!ok) {
				break;
			}
			ok = Storage::As<Storage::BSScript::Internal::FunctionMessage>(message).Write(context);
		}

		if (!ok) {
			FormatAndPostMessage("Failed to write function call/return message to save game", Severity::kError);
		}
		return ok;
	}

	bool VirtualMachine::WriteSuspendedStacks(SaveStorageWrapper* a_wrapper)
	{
		const auto context = MakeSaveContext(a_wrapper);

		// Both lists have the same shape: a u32 count (queue entries and overflow), the queue's entries (under its own lock), then the overflow entries
		const auto writeList = [&](auto& a_queue, BSTArray<SuspendedStack>& a_overflow) {
			if (a_wrapper->WriteValue<std::uint32_t>(a_queue.size() + a_overflow.size()) != BSStorageDefs::ErrorCode::kSuccess) {
				return false;
			}

			for (auto& entry : a_queue.Locked()) {
				if (!Storage::As<Storage::BSScript::Internal::SuspendedStack>(entry).Write(context)) {
					return false;
				}
			}
			for (auto& entry : a_overflow) {
				if (!Storage::As<Storage::BSScript::Internal::SuspendedStack>(entry).Write(context)) {
					return false;
				}
			}
			return true;
		};

		// The stacks waiting to be suspended first, then the ones waiting to be resumed
		const bool ok = writeList(*stacksToSuspend, *stacksToSuspendOverflow) &&
		                writeList(*stacksToResume, *stacksToResumeOverflow);
		if (!ok) {
			FormatAndPostMessage("Failed to write suspended stack to save game", Severity::kError);
		}
		return ok;
	}

	// ------------------------------- Save: section 8 -------------------------------
	// See `Storage` for the items
	bool VirtualMachine::WriteQueuedUnbinds(SaveStorageWrapper* a_wrapper)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const auto context = MakeSaveContext(a_wrapper);

		bool ok = a_wrapper->WriteValue<std::uint32_t>(queuedUnbinds.size()) == ErrorCode::kSuccess;
		for (auto& unbind : queuedUnbinds) {
			if (!ok) {
				break;
			}
			ok = Storage::BSScript::Object::WriteQueuedUnbind(context, unbind.obj.get(), unbind.refCount);
		}

		if (!ok) {
			FormatAndPostMessage("Failed to write queued unbind array to save game", Severity::kError);
		}
		return ok;
	}

	// ------------------------------- Load -------------------------------
	Storage::LoadContext VirtualMachine::MakeLoadContext(LoadStorageWrapper* a_wrapper)
	{
		return { a_wrapper, &readableStringTable, &readableTypeTable, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), errorLogger, handlePolicy };
	}

	// Takes the stack out of the running stacks: unlocks the objects its frames hold, pops the frames and forgets the stack. For a stack that must not run
	void VirtualMachine::DiscardRunningStack(const BSTSmartPointer<Stack>& a_stack)
	{
		if (!a_stack) {
			return;
		}
		for (auto* frame = a_stack->top; frame != nullptr;) {
			if (frame->self.IsObject() && frame->self.GetObject() != nullptr) {
				frame->self.GetObject()->UnlockFromStack(a_stack.get());
			}
			frame = frame->previousFrame;  // Read before the pop frees the frame
			a_stack->PopFrame();
		}
		allRunningStacks.erase(a_stack->stackID);
	}

	// Makes the object of a detached object record: not bound to anything, queued for cleanup like every detached object
	bool VirtualMachine::CreateDetachedObject(const BSFixedString& a_className, BSTSmartPointer<Object>& a_objPtr)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);

		a_objPtr = nullptr;

		BSTSmartPointer<ObjectTypeInfo> type = nullptr;
		if (!GetScriptObjectType1(a_className, type)) {
			return false;
		}

		a_objPtr = Object::Create(type, handlePolicy, 0);
		objectsAwaitingCleanup.push_back(a_objPtr);
		a_objPtr->Initialize();
		return true;
	}

	// The attached objects, then the detached ones, then the function messages queued while they were made
	bool VirtualMachine::ReadObjectTable(LoadStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, std::uint32_t* a_objectCount, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		using CallType = IFuncCallQuery::CallType;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);

		const auto context = MakeLoadContext(a_wrapper);
		const auto post = [this](Severity a_severity, const char* a_format, auto... a_args) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, a_args...);
			FormatAndPostMessage(message, a_severity);
		};

		// Vanilla keeps these in a scrap set: the objects the records resolved to that already existed. Holds a reference to each
		std::unordered_map<Object*, BSTSmartPointer<Object>> reusedObjects;

		// Phase A: the attached objects
		bool ok = a_wrapper->ReadValue(*a_objectCount) == ErrorCode::kSuccess;

		{
			BSSpinLockGuard objectGuard(objectLock);
			if (objectTable.empty()) {
				objectTable.reserve(*a_objectCount);
			}
		}

		for (std::uint32_t i = 0; ok && i < *a_objectCount; ++i) {
			Storage::BSScript::Internal::AttachedScript::TableEntry entry;
			if (!Storage::BSScript::Internal::AttachedScript::ReadTableEntry(context, a_handle, entry)) {
				ok = false;
				break;
			}

			BSTSmartPointer<Object> object;
			bool                    needsBinding = false;

			if (FindBoundObjectNoLock(entry.gameHandle, entry.className.c_str(), object, true)) {
				reusedObjects.emplace(object.get(), object);
			} else {
				const VMHandle movedFrom = handlePolicy->GetHandleScriptsMovedFrom(entry.gameHandle);
				if (movedFrom != handlePolicy->EmptyHandle() && FindBoundObjectNoLock(movedFrom, entry.className.c_str(), object, true)) {
					reusedObjects.emplace(object.get(), object);
					needsBinding = true;
				} else if (CreateObjectWithProperties(entry.className, 0, object) && object) {
					needsBinding = true;  // A new object is not part of the reused set
				}
			}

			if (needsBinding) {
				TLSTaskFlagGuard bindGuard(TLSTaskFlagGuard::unk18);  // `ObjectBindPolicy::HandleLoadedBinding`, folded
				HandleLoadedBinding(object, entry.gameHandle, entry.diskLoaded != 0);
			}

			if (!object) {
				post(Severity::kError, "Unable to re-create a %s object attached to", entry.className.c_str());  // The original's format has no handle argument
				*a_loadOk = false;
				continue;
			}

			BSSpinLockGuard objectGuard(objectLock);
			const auto      it = objectTable.find(entry.id);
			if (it != objectTable.end() && it->second != nullptr) {
				post(Severity::kError, "Duplicate object handle 0x%X loaded from object handle table - second object ignored", static_cast<std::uint32_t>(entry.id));
				*a_loadOk = false;
			} else {
				objectTable.insert_or_assign(entry.id, object);  // Also replaces a stored null
			}
		}

		// Phase B: the detached objects. Their count is added to the total the object data reader loops over
		if (ok) {
			std::uint32_t detachedCount = 0;
			ok = a_wrapper->ReadValue(detachedCount) == ErrorCode::kSuccess;
			*a_objectCount += detachedCount;

			for (std::uint32_t i = 0; ok && i < detachedCount; ++i) {
				VMHandle      id = 0;
				BSFixedString className("");
				if (!Storage::BSScript::Object::ReadDetachedEntry(context, id, className)) {
					ok = false;
					break;
				}

				BSTSmartPointer<Object> object;
				if (!CreateDetachedObject(className, object) || !object) {
					post(Severity::kError, "Unable to re-create a %s object which is detached", className.c_str());
					*a_loadOk = false;
					continue;
				}

				BSSpinLockGuard objectGuard(objectLock);
				const auto      it = objectTable.find(id);
				if (it == objectTable.end() || it->second == nullptr) {
					objectTable.insert_or_assign(id, object);
					continue;
				}

				// The ID was registered already: when that object is attached to a game object it is taken out of the attached scripts
				const BSTSmartPointer<Object> existing = it->second;
				bool                          forciblyDetached = false;
				if (existing->GetHandle() != handlePolicy->EmptyHandle()) {
					const VMHandle attachedHandle = existing->GetHandle();
					if (const auto scriptsIt = attachedScripts.find(attachedHandle); scriptsIt != attachedScripts.end()) {
						auto& scripts = scriptsIt->second;
						for (auto& script : scripts) {
							if (script.get() == existing.get()) {
								scripts.erase(&script);
								if (scripts.empty()) {
									attachedScripts.erase(attachedHandle);
								}
								forciblyDetached = true;  // The original has no handle reset and no cleanup push here
								break;
							}
						}
					}
				}

				if (forciblyDetached) {
					objectTable.insert_or_assign(id, object);  // The new detached object replaces the old attached one
					post(Severity::kWarning, "Object handle 0x%X is in the detached array but is already attached to a C object. Object has been forcibly detached.", static_cast<std::uint32_t>(id));
				} else {
					post(Severity::kError, "Duplicate object handle 0x%X loaded from object handle table (detached section) - second object ignored", static_cast<std::uint32_t>(id));
					*a_loadOk = false;
				}
			}
		}

		// Phase C (always runs): making and binding objects queued function messages. Messages for objects that already existed are dropped (their saved state replaces them),
		// the rest are kept and queued again
		BSSpinLockGuard funcQueueGuard(funcQueueLock);

		std::vector<std::pair<BSTSmartPointer<Stack>, BSTSmartPointer<IFuncCallQuery>>> keptMessages;

		FunctionMessage message{};
		while (PopNextFunctionMessage(message)) {
			bool keep = false;
			if (message.funcQuery) {
				CallType                        callType = CallType::kMember;
				BSTSmartPointer<ObjectTypeInfo> typeInfo;
				BSFixedString                   name("");
				Variable                        self;
				BSScrapArray<Variable>          args;
				if (message.funcQuery->GetFunctionCallInfo(callType, typeInfo, name, self, args)) {
					BSTSmartPointer<Object> selfObject;
					if (self.IsObject()) {
						selfObject = self.GetObject();
					}
					keep = selfObject && !reusedObjects.contains(selfObject.get());
				}
			}

			if (keep) {
				keptMessages.emplace_back(message.stack, message.funcQuery);
			} else {
				DiscardRunningStack(message.stack);
			}
		}

		for (const auto& [stack, query] : keptMessages) {
			if (!QueueFunctionCall(stack, query)) {
				FormatAndPostMessage("Unable to restore a function call request - an object may fail to be initialized", Severity::kError);
				*a_loadOk = false;
			}
		}

		return ok;
	}

	// The array table: every saved array is made again, empty at its saved length (`ReadArrays` fills the elements)
	bool VirtualMachine::ReadArrayTable(LoadStorageWrapper* a_wrapper, std::uint32_t* a_arrayCount, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);

		const auto context = MakeLoadContext(a_wrapper);
		const auto post = [this](const char* a_format, auto... a_args) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, a_args...);
			FormatAndPostMessage(message, Severity::kError);
		};

		bool ok = a_wrapper->ReadValue(*a_arrayCount) == ErrorCode::kSuccess;

		std::uint8_t kind = 0;  // Kept from entry to entry as in the original: a failed read leaves the previous entry's value

		for (std::uint32_t i = 0; ok && i < *a_arrayCount; ++i) {
			Storage::BSScript::Array::TableEntry entry;
			if (!Storage::BSScript::Array::ReadTableEntry(context, kind, entry, a_loadOk)) {
				ok = false;
				break;
			}

			TypeInfo elementType(static_cast<TypeInfo::RawType>(entry.elementKind));
			bool     classKnown = true;
			if (entry.elementKind == 1) {
				BSTSmartPointer<ObjectTypeInfo> classType;
				classKnown = GetScriptObjectType1(entry.className, classType) && classType;
				if (classKnown) {
					elementType = TypeInfo(classType->GetRawType());
				}
			}

			BSTSmartPointer<Array> array;
			if (!classKnown || !CreateArrayNoLock(elementType, entry.length, array) || !array) {
				post("Unable to re-create array 0x%08X", static_cast<std::uint32_t>(entry.id));
				*a_loadOk = false;
				continue;
			}

			BSSpinLockGuard objectGuard(objectLock);
			const auto      it = arrayTable.find(entry.id);
			if (it != arrayTable.end() && it->second != nullptr) {
				post("Duplicate array handle 0x%X loaded from object handle table - second object ignored", static_cast<std::uint32_t>(entry.id));
				*a_loadOk = false;
			} else {
				arrayTable.insert_or_assign(entry.id, array);
			}
		}

		return ok;
	}

	// The stack table: the stacks are made empty (`ReadStacks` fills them) and the stacks that were running before the load are put back
	bool VirtualMachine::ReadStackTable(LoadStorageWrapper* a_wrapper, std::uint32_t* a_stackCount, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const auto context = MakeLoadContext(a_wrapper);

		// The stacks running before the load: copied, then the running table is emptied
		BSTHashMap<VMStackID, BSTSmartPointer<Stack>> existingStacks;
		existingStacks.reserve(allRunningStacks.size());
		for (const auto& [id, existingStack] : allRunningStacks) {
			existingStacks.emplace(id, existingStack);
		}
		allRunningStacks.clear();

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		// `nextStackID` is replaced even when the count read after it fails
		bool ok = a_wrapper->ReadValue(nextStackID) == ErrorCode::kSuccess &&
		          a_wrapper->ReadValue(*a_stackCount) == ErrorCode::kSuccess;
		if (!ok) {
			FormatAndPostMessage("Unable to load basic stack information from save game", Severity::kError);
		}

		BSTSmartPointer<Stack>                 stack;  // Kept from entry to entry like the original: `CreateStackImpl` leaves it alone for an ID that is in use
		BSTSmartPointer<IStackCallbackFunctor> noCallback;

		for (std::uint32_t i = 0; ok && i < *a_stackCount; ++i) {
			VMStackID stackID = 0;
			bool      waitingOnLatent = false;
			if (!Storage::BSScript::Stack::ReadTableEntry(context, stackID, waitingOnLatent)) {
				ok = false;
				break;
			}

			CreateStackImpl(stackID, Stack::StackType::kNormal, noCallback, stack);
			if (!stack) {
				char message[0x400];
				std::snprintf(message, sizeof(message), "Unable to recreate stack %u from save game", static_cast<unsigned>(stackID));
				FormatAndPostMessage(message, Severity::kError);
				*a_loadOk = false;
			} else if (waitingOnLatent) {
				waitingLatentReturns.insert_or_assign(stack->stackID, stack);
			}
		}

		// The stacks that were running: kept under their ID, or renumbered when a loaded stack took it
		for (const auto& [existingID, existingStack] : existingStacks) {
			const BSTSmartPointer<Stack> oldStack = existingStack;

			const auto it = allRunningStacks.find(existingID);
			if (it == allRunningStacks.end() || it->second == nullptr) {
				allRunningStacks.insert_or_assign(existingID, oldStack);
				continue;
			}

			oldStack->stackID = nextStackID;
			allRunningStacks.insert_or_assign(nextStackID, oldStack);

			for (;;) {
				++nextStackID;
				const auto used = allRunningStacks.find(nextStackID);
				if (used == allRunningStacks.end() || used->second == nullptr) {
					break;
				}

				char message[0x400];
				std::snprintf(message, sizeof(message), "warning: stack id %d already used - checking next one", static_cast<int>(nextStackID));
				errorLogger->PostErrorImpl(message, Severity::kWarning);
			}
		}

		return ok;
	}

	// The object data of section 3: every object in the table, in the order the object table listed them
	bool VirtualMachine::ReadObjects(LoadStorageWrapper* a_wrapper, std::uint32_t a_objectCount, bool* a_loadOk, std::unordered_set<VMStackID>& a_pendingResetOwners)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  objectGuard(objectLock);  // Held for the whole loop

		const auto context = MakeLoadContext(a_wrapper);
		const auto post = [this](const char* a_format, VMHandle a_handle) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, static_cast<std::uint32_t>(a_handle));
			FormatAndPostMessage(message, Severity::kError);
		};

		bool ok = true;
		for (std::uint32_t index = 0; ok && index < a_objectCount; ++index) {
			VMHandle handle = 0;
			ok = ReadVMHandle(a_wrapper, handle);
			if (!ok) {
				FormatAndPostMessage("Unable to load object handle from save game", Severity::kError);
				break;
			}

			// The object was made by the object table. An entry without an object is read anyway, to get past its record
			BSTSmartPointer<Object> object;
			if (const auto it = objectTable.find(handle); it != objectTable.end()) {
				object = it->second;
			}

			bool      objectOk = true;
			VMStackID ownerStackID = 0;
			ok = Storage::BSScript::Object::Read(context, object.get(), &objectOk, &ownerStackID);

			if (!object) {
				post("Object 0x%X not found on load", handle);
				*a_loadOk = false;
			} else if (!ok || !objectOk) {
				post("Unable to load object 0x%X from save game", handle);
				*a_loadOk = false;
			} else if (object->GetOwningStack() != nullptr && object->IsPendingReset()) {
				a_pendingResetOwners.insert(ownerStackID);
			}
		}

		return ok;
	}

	// The elements of every saved array
	bool VirtualMachine::ReadArrays(LoadStorageWrapper* a_wrapper, std::uint32_t a_arrayCount, bool* a_loadOk)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  objectGuard(objectLock);  // Held for the whole loop

		const auto context = MakeLoadContext(a_wrapper);
		const auto post = [this](const char* a_format, VMHandle a_id) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, static_cast<std::uint32_t>(a_id));
			FormatAndPostMessage(message, Severity::kError);
		};

		bool ok = true;
		for (std::uint32_t i = 0; ok && i < a_arrayCount; ++i) {
			VMHandle id = 0;
			if (!ReadVMHandle(a_wrapper, id)) {
				ok = false;
				FormatAndPostMessage("Unable to load array handle from save game", Severity::kError);
				break;
			}

			BSTSmartPointer<Array> array;
			if (const auto it = arrayTable.find(id); it != arrayTable.end()) {
				array = it->second;  // May be null
			}

			bool arrayOk = true;
			ok = Storage::BSScript::Array::Read(context, array.get(), &arrayOk);  // A null array still reads its record

			if (!array) {
				post("Array 0x%08X not found on load", id);
				*a_loadOk = false;
			} else if (!ok || !arrayOk) {
				post("Unable to load array 0x%08X from save game", id);
				*a_loadOk = false;
			}
		}

		return ok;
	}

	// The data of every running stack
	bool VirtualMachine::ReadStacks(LoadStorageWrapper* a_wrapper, std::uint32_t a_stackCount, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto context = MakeLoadContext(a_wrapper);
		const auto post = [this](const char* a_format, std::uint32_t a_id) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, a_id);
			FormatAndPostMessage(message, Severity::kError);
		};

		bool                    ok = true;     // The stream is still in step
		bool                    allOk = true;  // Every stack loaded
		BSScrapArray<VMStackID> failedStackIDs;

		for (std::uint32_t i = 0; i < a_stackCount && ok; ++i) {
			VMStackID stackID = 0;
			ok = a_wrapper->ReadValue(stackID) == ErrorCode::kSuccess;
			if (!ok) {
				FormatAndPostMessage("Unable to load stack ID from save game", Severity::kError);  // `allOk` is not cleared, as in the original
				break;
			}

			BSTSmartPointer<Stack> stack;
			if (const auto it = allRunningStacks.find(stackID); it != allRunningStacks.end()) {
				stack = it->second;
			}
			if (!stack) {
				post("Stack %u not found on load", static_cast<std::uint32_t>(stackID));  // The body is not skipped: the stream goes out of step, as in the original
				allOk = false;
				continue;
			}

			bool stackOk = true;
			ok = Storage::As<Storage::BSScript::Stack>(*stack).ReadBody(context, stackCallbackSaveInterface, &stackOk);
			if (!ok || !stackOk) {
				post("Unable to load stack %u from save game", static_cast<std::uint32_t>(stackID));
				allOk = false;
				failedStackIDs.push_back(stackID);
			}
		}

		if (a_stackCount != 0 && !(ok && allOk)) {
			// Stacks that were loaded half way, or that never got a tasklet, must not run: collected first, then discarded
			std::vector<BSTSmartPointer<Stack>> discard;
			for (auto& [id, stack] : allRunningStacks) {
				if (!stack) {
					continue;  // The original dereferences it without a check
				}
				const bool failed = std::find(failedStackIDs.begin(), failedStackIDs.end(), stack->stackID) != failedStackIDs.end();
				if ((!stack->owningTasklet && stack->frames > 0) || failed) {
					discard.push_back(stack);
				}
			}
			for (const auto& stack : discard) {
				DiscardRunningStack(stack);
			}
		}

		*a_loadOk = *a_loadOk && allOk;
		return ok;
	}

	// The function call and return messages that were waiting to run
	bool VirtualMachine::ReadFunctionMessages(LoadStorageWrapper* a_wrapper, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto context = MakeLoadContext(a_wrapper);

		std::uint32_t count = 0;
		bool          ok = a_wrapper->ReadValue(count) == ErrorCode::kSuccess;  // Stays 0 when the read fails

		FunctionMessage message{};  // One for the whole loop, as in the original: the read overwrites it
		for (std::uint32_t i = 0; i < count && ok; ++i) {
			bool messageOk = true;
			ok = Storage::As<Storage::BSScript::Internal::FunctionMessage>(message).Read(context, &messageOk);

			if (!ok || !messageOk) {
				FormatAndPostMessage("Failed to read function call/return message from save game", Severity::kError);
				*a_loadOk = false;
			} else {
				if (!funcMsgQueue.Push(&message)) {
					overflowFuncMsgs.push_back(message);
				}
				uiWaitingFunctionMessages += 1;  // Only when it was read
			}
		}
		return ok;
	}

	// One list of section 5: the stacks waiting to be suspended or resumed
	bool VirtualMachine::ReadSuspendedStacks(LoadStorageWrapper* a_wrapper, BSTCommonStaticMessageQueue<SuspendedStack, 128>* a_queue, BSTArray<SuspendedStack>* a_overflow, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto context = MakeLoadContext(a_wrapper);

		std::uint32_t count = 0;
		bool          ok = a_wrapper->ReadValue(count) == ErrorCode::kSuccess;

		SuspendedStack          suspended{};  // One for the whole loop, as in the original: the read overwrites it
		BSScrapArray<VMStackID> failedStackIDs;

		for (std::uint32_t i = 0; i < count && ok; ++i) {
			bool recordOk = true;
			ok = Storage::As<Storage::BSScript::Internal::SuspendedStack>(suspended).Read(context, &recordOk);

			if (!ok || !recordOk) {
				FormatAndPostMessage("Failed to read suspended stack from save game", Severity::kError);
				*a_loadOk = false;
				if (suspended.stack) {
					failedStackIDs.push_back(suspended.stack->stackID);
				}
			} else if (!a_queue->Push(&suspended)) {
				a_overflow->push_back(suspended);
			}
		}

		if (!failedStackIDs.empty()) {
			BSSpinLockGuard runningStacksGuard(runningStacksLock);
			for (const auto stackID : failedStackIDs) {
				const auto it = allRunningStacks.find(stackID);
				if (it == allRunningStacks.end()) {
					continue;
				}
				const BSTSmartPointer<Stack> stack = it->second;  // A reference outlives the erase
				DiscardRunningStack(stack);
			}
		}
		return ok;
	}

	// The queued unbinds: the object and the number of references to release for each
	bool VirtualMachine::ReadQueuedUnbinds(LoadStorageWrapper* a_wrapper, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk18);

		const auto context = MakeLoadContext(a_wrapper);

		std::uint32_t count = 0;
		bool          ok = a_wrapper->ReadValue(count) == ErrorCode::kSuccess;

		for (std::uint32_t i = 0; i < count && ok; ++i) {
			VMHandle      id = 0;
			std::uint32_t refCount = 0;
			ok = Storage::BSScript::Object::ReadQueuedUnbind(context, id, refCount);

			BSTSmartPointer<Object> object;
			*a_loadOk = GetSavedObject(id, object) && *a_loadOk;  // Also after a failed read, as in the original

			if (ok && object) {
				queuedUnbinds.push_back({ .obj = object, .refCount = refCount });
			}
		}

		if (!ok) {
			FormatAndPostMessage("Failed to read queued unbind array from save game", Severity::kError);
		}
		return ok;
	}

	// The end of the load for saves that were made while an object owned by a stack was waiting to be reset: those stacks are taken out of the suspended stacks the load
	// read and suspended again one by one, so they wait for the reset
	void VirtualMachine::SuspendPendingResetOwners(const std::unordered_set<VMStackID>& a_owners)
	{
		BSSpinLockGuard guard(suspendQueueLock);

		std::vector<SuspendedStack> ownedStacks;  // A scrap array in vanilla

		// Takes the entries whose stack is one of the owners and is not running out of an overflow array, keeping their order
		const auto takeOwned = [&](BSTArray<SuspendedStack>& a_overflow) {
			for (auto it = a_overflow.begin(); it != a_overflow.end();) {
				const auto* stack = it->stack.get();
				if (stack != nullptr && a_owners.contains(stack->stackID) && stack->state != Stack::State::kRunning) {
					ownedStacks.push_back(*it);
					it = a_overflow.erase(it);
				} else {
					++it;
				}
			}
		};
		takeOwned(*stacksToSuspendOverflow);
		takeOwned(*stacksToResumeOverflow);

		// Moves up to half as many entries, and one more, out of each queue into its overflow array (resume queue first, then the suspend queue)
		const std::uint32_t drainCount = static_cast<std::uint32_t>(ownedStacks.size() >> 1) + 1;
		bool                suspendDrained = false;
		bool                resumeDrained = false;
		for (std::uint32_t drained = 0; (!suspendDrained || !resumeDrained) && drained < drainCount; ++drained) {
			SuspendedStack entry{};

			if (!resumeDrained) {
				if (stacksToResume->Pop(&entry)) {
					stacksToResumeOverflow->push_back(entry);
				} else {
					resumeDrained = true;
				}
			}

			if (!suspendDrained) {
				if (stacksToSuspend->Pop(&entry)) {
					stacksToSuspendOverflow->push_back(entry);
				} else {
					suspendDrained = true;
				}
			}
		}

		// Suspend them again. The two queues swap roles after each one, like `ProcessResumeQueue` does
		for (const auto& owned : ownedStacks) {
			SuspendStack(owned.stack, owned.funcCallQuery);
			std::swap(stacksToSuspend, stacksToResume);
			std::swap(stacksToSuspendOverflow, stacksToResumeOverflow);
		}
	}
}
