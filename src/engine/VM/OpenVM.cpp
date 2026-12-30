#include "OpenVM.h"

#include "../Storage/Storage.h"
#include "engine/Storage/BSScript/Array.h"
#include "engine/Storage/BSScript/Internal/AttachedScript.h"
#include "engine/Storage/BSScript/Internal/FunctionMessage.h"
#include "engine/Storage/BSScript/Internal/IFuncCallQuery.h"
#include "engine/Storage/BSScript/Internal/SuspendedStack.h"
#include "engine/Storage/BSScript/Object.h"
#include "engine/Storage/BSScript/ReadableStringTable.h"
#include "engine/Storage/BSScript/ReadableTypeTable.h"
#include "engine/Storage/BSScript/Stack.h"
#include "engine/Storage/BSScript/StackFrame.h"
#include "engine/Storage/BSScript/WritableStringTable.h"
#include "engine/Storage/BSScript/WritableTypeTable.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../BSScript/Internal/RawFuncCallQuery.h"
#include "engine/BSScript/Internal/VMInterface.h"
#include "engine/BSScript/LinkerProcessor.h"
#include "engine/BSScript/Util.h"
#include "engine/Stack/Memory/SlabMemoryPagePolicy.h"
#include "engine/TLSTaskFlagGuard.h"
#include "engine/Tasklet/WorkerNatives.h"
#include "engine/VRPlayroom.h"

#include "SKSE/Impl/Util.h"

#undef GetObject  // For BSScript::Variable::GetObject
namespace
{
	// Intentionally leaked: with the OpenVM and VMInterface split, doing a true teardown is risky and could cause a crash on shutdown of sorts. The expectation/assumption
	// is that the VM only tears down when the game is actively closing/shutting down, so the process is expected to die shortly. Leaking this
	// is inconsequential from that expectation
	std::unique_ptr<Engine::BSScript::Internal::OpenVM>& openVMSingleton = *new std::unique_ptr<Engine::BSScript::Internal::OpenVM>();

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
		// DIVERGENCE: vanilla only advanced `cur` when nothing was erased, and ended the pass when `cur` came back to the saved cursor.
		// After an erase at the starting cursor `cur == a_cursor` still held, so the pass stopped after a single release and the rest of
		// the cleanup budget went unused (the bug GC Bug Fix patches in ProcessArrayCleanup/ProcessObjectCleanup).
		// Count the elements still to examine in this lap instead: an erase moves the last element into `cur` (examined
		// next), a kept element advances `cur`, and the lap ends after as many steps as there were elements at the start.
		// The saved cursor is no longer compared, so an erase cannot end the lap early.
		auto remaining = a_array.size();
		while (!empty && remaining > 0) {
			--remaining;
			if (a_shouldErase(a_array[cur])) {
				// Move the last entry into the gap like the original, so an erase does not shift the whole list
				auto dead = std::move(a_array[cur]);
				if (cur + 1 < a_array.size()) {
					a_array[cur] = std::move(a_array[a_array.size() - 1]);
				}
				a_array.pop_back();
				dead = nullptr;  // releases the array's reference (original: decrement + free on zero)
				empty = a_array.empty();
				if (empty) {
					break;
				}
			} else {
				++cur;
			}

			if (cur >= a_array.size()) {
				cur = 0;
			}
			if (a_budgetMS > 0.0f && std::chrono::steady_clock::now() - startTime > budget) {
				break;
			}
		}
		a_cursor = cur;
	}

	void TaskProcess(void* a_tasklet)
	{
		const auto tasklet = reinterpret_cast<Engine::BSScript::Internal::CodeTasklet*>(a_tasklet);
		return tasklet->Process();
	}

	/*Noting divergence from original Skyrim. We pass stack and ErrorLogger manually to avoid the logging in `AttemptFunctionCall`
	 * This means each individual argument error is its own full stack error log.
	*/
	bool ValidateSignatureAndFixupNones(const BSTSmartPointer<IFunction>& a_func, BSScrapArray<Variable>& a_args, ErrorLogger* a_errorLogger, const BSTSmartPointer<Stack>& a_stack)
	{
		bool validArgs = true;
		// DIVERGENCE: Use a scope exit block to report invalid args
		const stl::scope_exit logError{ [&] {
			if (validArgs) {
				return;
			}

			Engine::BSScript::FormatAndPostError(
				a_errorLogger,
				a_stack.get(),
				ErrorLogger::Severity::kError,
				"Function %s received incompatible args. Received arg types %s",
				Engine::BSScript::ConvertFunctionToString(a_func.get()).c_str(),
				Engine::BSScript::ConvertArgsToTypesAsString(a_args).c_str());
		} };

		Engine::TLSTaskFlagGuard guard(Engine::TLSTaskFlagGuard::unk14);

		const auto expected = a_func->GetParamCount();
		const auto actual = a_args.size();

		if (expected != actual) {
			validArgs = false;
			return false;
		}

		for (std::uint32_t i = 0; i < expected; ++i) {
			BSFixedString paramName;
			TypeInfo      paramType{};
			a_func->GetParam(i, paramName, paramType);

			Variable& arg = a_args[i];

			if (arg.GetType() == paramType) {
				continue;
			}

			if (!arg.IsNoneObject()) {
				validArgs = false;
			} else if (paramType.GetUnmangledRawType() == TypeInfo::RawType::kObject) {
				a_args[i] = Variable(paramType);
			} else {
				Engine::BSScript::FormatAndPostError(a_errorLogger, a_stack.get(), ErrorLogger::Severity::kWarning, "Passing NONE to non-object argument %u. ", i + 1);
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

	[[maybe_unused]] bool IsVRPlayroomQuestInStack(const BSTSmartPointer<Stack>& a_stack, const RE::BSTSmartPointer<Internal::IFuncCallQuery>& a_funcCallQuery)
	{
		StackFrame* stackFrame = a_stack->top;
		if (stackFrame == nullptr && a_funcCallQuery != nullptr) {
			Internal::IFuncCallQuery::CallType  ignore;
			RE::BSTSmartPointer<ObjectTypeInfo> scriptInfo;
			Variable                            ignore2;
			RE::BSScrapArray<Variable>          ignore3;
			RE::BSFixedString                   ignore1;
			a_funcCallQuery->GetFunctionCallInfo(ignore, scriptInfo, ignore1, ignore2, ignore3);
			if (scriptInfo && scriptInfo.get() && stl::string::icontains(scriptInfo->GetName(), "vrplayroom")) {
				return true;  // function query is for VRPlayroom stuff, but a stackframe may not have been created yet, let it through
			}
			return false;
		}
		while (stackFrame != nullptr) {  // Loop through all frames in the stack
			if (stackFrame->owningFunction && stackFrame->owningFunction.get()) {
				if (stl::string::icontains(std::string(stackFrame->owningFunction->GetObjectTypeName().c_str()), "vrplayroom")) {
					return true;
				}
			}
			stackFrame = stackFrame->previousFrame;
		}
		return false;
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
		if (liveIt == a_attachedScripts.end())
			return;

		if (!a_onlyDiskLoaded) {
			// Pinned released everything already, no need to loop
			a_attachedScripts.erase(liveIt);
			return;
		}

		auto& live = liveIt->second;
		for (const auto& released : pinnedScripts) {
			if (!released.DiskLoaded())
				continue;

			for (auto& entry : live) {
				if (entry.get() == released.get()) {
					live.erase(&entry);
					break;
				}
			}
		}
		if (live.empty())
			a_attachedScripts.erase(liveIt);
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
		friend class Engine::BSScript::Internal::VirtualMachine;

	public:
		ReloadListBuilder(const BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>* a_objectMap, const BSTSet<BSFixedString>& a_changedClasses, BSScrapArray<BSFixedString>& a_out) : objectMap(a_objectMap), changedClasses(a_changedClasses), out(a_out) {}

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
			if (!Engine::BSScript::Internal::OpenVM::GetSingleton()->GetScriptObjectTypeNoLoad1(a_className, type)) {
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

		const BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>* objectMap;
		const BSTSet<BSFixedString>&                                      changedClasses;
		BSScrapArray<BSFixedString>&                                      out;
		std::unordered_map<const char*, std::unique_ptr<ReloadNode>>      nodes;
		std::unordered_set<const char*>                                   visited;
	};
}

namespace Engine::BSScript::Internal
{
	OpenVM::OpenVM(VMInterface* a_interface) :
		vmInterface(a_interface)
	{
		// DIVERGENCE: The vanilla memory policy, with vanilla INI options, hands out small pages for each frame, causing N stackframes to be N pages in most cases. This
		// causes longer search times for simple local variable access
		// The new slab policy favors CPU time (minimal page creation/destruction/searching, minimal heap access) at the cost of memory (large pages upfront). Even in extreme, extreme cases, stackframe page allocation
		// should only be a couple MBs which, while memory inefficient, is sufficiently small enough to be worth having for the performance benefits
		a_interface->memoryPagePolicy = &SlabMemoryPagePolicy::GetSingleton();
	}

	OpenVM::~OpenVM() = default;

	OpenVM* OpenVM::GetSingleton()
	{
		return openVMSingleton.get();
	}

	void OpenVM::CreateSingleton(VMInterface* a_interface)
	{
		openVMSingleton = std::make_unique<OpenVM>(a_interface);
	}

	void OpenVM::SetLinkedCallback(ILoader* a_callback)
	{
		BSSpinLockGuard guard(vmInterface->typeInfoLock);
		vmInterface->linker.SetLoader(a_callback);
	}

	void OpenVM::TraceStack(const char* a_str, const VMStackID a_stackID, const Severity a_severity)
	{
		BSTSmartPointer<Stack> foundStack;
		{
			BSSpinLockGuard guard(vmInterface->runningStacksLock);

			const auto it = vmInterface->allRunningStacks.find(a_stackID);
			if (it != vmInterface->allRunningStacks.end()) {
				foundStack = it->second;
			}
		}

		FormatAndPostError(vmInterface->errorLogger, foundStack.get(), a_severity, "%s", a_str);
	}

	void OpenVM::FormatAndPostMessage(const char* a_message, Severity a_severity)
	{
		char message[0x400];
		FormatMessage(a_message, a_severity, message, sizeof(message));  // sub_141241020
		vmInterface->errorLogger->PostMessageBySeverity(message, a_severity);
	}

	void OpenVM::Update(float a_budget)
	{
		// DIVERGENCE: Suspended stack manager greatly frees up CPU for the resume tasks with the vast majority
		// of suspended stack retry polling gone. The budget is shifted to give more weight to the function messages
		// to prioritize script throughput
		constexpr float kMessageBudgetFrac = 0.70f;  // Move 25% of the budget from resume to message
		constexpr float kResetBudgetFrac = 0.05f;
		constexpr float kArrayCleanupBudgetFrac = 0.05f;
		constexpr float kObjectCleanupBudgetFrac = 0.05f;
		constexpr float kResumeBudgetFrac = 0.15f;

		const float messageBudget = kMessageBudgetFrac * a_budget;
		const float resetBudget = kResetBudgetFrac * a_budget;
		const float arrayCleanupBudget = kArrayCleanupBudgetFrac * a_budget;
		const float objectCleanupBudget = kObjectCleanupBudgetFrac * a_budget;
		const float resumeBudget = kResumeBudgetFrac * a_budget;

		bool shouldSendStatsEvent = false;

		StatsEvent event{};

		// DIVERGENCE: For compatibility, a helper is added that slows specific functions that are known to mistime when ran back-to-back
		// The long term direction is to patch the individual functions to play nice with the speedups so scripts still have the expected end state
		// See the `Compatibility` README
		compatibilityHelper.MarkUpdateStart();

		const auto updateStart = std::chrono::steady_clock::now();

		{
			BSSpinLockGuard freezeGuard(vmInterface->frozenStacksLock);
			const bool      isFreezingOrFrozen = vmInterface->freezeState == VMInterface::FreezeState::kFreezing || vmInterface->freezeState == VMInterface::FreezeState::kFrozen;

			if (!vmInterface->freezeQuery->GetIsFrozen()) {
				if (isFreezingOrFrozen) {
					vmInterface->errorLogger->PostMessageBySeverity("VM is thawing...", Severity::kInfo);

					BSSpinLockGuard runningStacksGuard(vmInterface->runningStacksLock);
					for (const auto& [stackID, stack] : vmInterface->allRunningStacks) {
						if (stack->state != Stack::State::kRunning) {
							stack->freezeState = Stack::FreezeState::kUnfrozen;
						}
					}

					vmInterface->freezeState = VMInterface::FreezeState::kNotFrozen;
				}

				// DIVERGENCE: Update window. Opens before any process loop runs, tasklet workers can hand natives over from here on. The message queue runs last
				// and its tail serves them (see ProcessUpdateWindow). Nothing else waits on the workers, so the loops in between simply leave hand-overs pending
				OpenUpdateWindow();

				ProcessResetQueue(resetBudget);

				ProcessResumeQueue(resumeBudget, event.suspendedStacksCount);

				ProcessArrayCleanup(arrayCleanupBudget);

				ProcessObjectCleanup(objectCleanupBudget, event.detachedObjectCount);

				ProcessMessageQueue(messageBudget, a_budget, updateStart, event.runningStacksCount, event.functionMsgCount);

				BSSpinLockGuard typeInfoGuard(vmInterface->typeInfoLock);

				// A queued type is only unloaded once nothing else references it (the queue and objectTypeMap each hold one reference).
				// Types still in use stay queued for a later pass.
				for (std::uint32_t i = 0; i < vmInterface->typesToUnload.size();) {
					if (vmInterface->typesToUnload[i]->GetRefCount() > 2) {
						++i;
						continue;
					}

					// Original takes a reference on the mapped value so it survives both erases below
					BSTSmartPointer<ObjectTypeInfo> mapped = nullptr;
					if (const auto it = vmInterface->objectTypeMap.find(vmInterface->typesToUnload[i]->name); it != vmInterface->objectTypeMap.end()) {
						mapped = it->second;
					}
					// Only erase the map entry if it is this very type (a newer link of the same name must survive)
					if (mapped == vmInterface->typesToUnload[i]) {
						vmInterface->objectTypeMap.erase(vmInterface->typesToUnload[i]->name);
					}

					vmInterface->typesToUnload.erase(&vmInterface->typesToUnload[i]);
				}

				if (vmInterface->typesToUnload.empty()) {
					vmInterface->typesToUnload.shrink_to_fit();  // original releases the array storage once empty
				}

				shouldSendStatsEvent = true;
			} else if (!isFreezingOrFrozen) {
				vmInterface->errorLogger->PostMessageBySeverity("VM is freezing...", Severity::kInfo);
				BSSpinLockGuard runningStacksGuard(vmInterface->runningStacksLock);

				for (const auto& [stackID, stack] : vmInterface->allRunningStacks) {
					stack->freezeState = Stack::FreezeState::kFreezing;
				}

				vmInterface->freezeState = VMInterface::FreezeState::kFreezing;
			} else if (AllStacksFrozen() && vmInterface->freezeState != VMInterface::FreezeState::kFrozen) {
				vmInterface->errorLogger->PostMessageBySeverity("VM is frozen", Severity::kInfo);
				vmInterface->freezeState = VMInterface::FreezeState::kFrozen;
			}
		}

		if (shouldSendStatsEvent) {
			static_cast<BSTEventSource<StatsEvent>*>(vmInterface.get())->SendEvent(&event);
		}
	}

	void OpenVM::UpdateTasklets([[maybe_unused]] float a_budget)
	{
		if (vmInterface->vmTasks.empty()) {
			return;
		}

		// Copies tasklets locally, then clears the instance buffer
		BSScrapArray<CodeTasklet*> codeTasklets;
		for (auto tasklet : vmInterface->vmTasks) {
			codeTasklets.push_back(tasklet);
		}
		vmInterface->vmTasks.clear();

		// The tasklets will self-insert themselves back into the tasks as-needed
		for (const auto task : codeTasklets) {
			task->Process();
		}
	}

	void OpenVM::SetOverstressed(bool a_set) { vmInterface->overstressed = a_set; };

	bool OpenVM::IsCompletelyFrozen() const
	{
		BSSpinLockGuard guard(vmInterface->frozenStacksLock);
		return vmInterface->freezeState == VMInterface::FreezeState::kFrozen;
	}

	bool OpenVM::RegisterObjectType(VMTypeID a_typeID, const char* a_className)
	{
		TLSTaskFlagGuard taskFlagGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  typeInfoGuard(vmInterface->typeInfoLock);

		BSFixedString className(a_className ? a_className : "");

		bool alreadyRegistered = false;

		// If className -> TypeID exists, it is already registered even if typeID -> className is not established
		// TODO: Investigate why that is the case after more RE
		if (vmInterface->objectTypeToTypeID.contains(className)) {
			alreadyRegistered = true;
		} else {
			if (vmInterface->typeIDToObjectType.contains(a_typeID)) {
				alreadyRegistered = true;
			} else {
				vmInterface->objectTypeToTypeID.insert({ className, a_typeID });
				vmInterface->typeIDToObjectType.insert({ a_typeID, className });
			}
		}
		return !alreadyRegistered;
	}

	bool OpenVM::GetScriptObjectType1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		TLSTaskFlagGuard taskFlagGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  typeInfoGuard(vmInterface->typeInfoLock);

		return GetOrLoadObjectTypeInfoNoLock(a_className, a_outTypeInfoPtr);
	}

	// Weirdly, this one does not have the taskFlag, should investigate
	bool OpenVM::GetScriptObjectType2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		a_outTypeInfoPtr = nullptr;
		BSSpinLockGuard typeInfoGuard(vmInterface->typeInfoLock);

		const auto it = vmInterface->typeIDToObjectType.find(a_typeID);
		if (it != vmInterface->typeIDToObjectType.end()) {
			const auto className = it->second;
			GetOrLoadObjectTypeInfoNoLock(className, a_outTypeInfoPtr);
		}

		return a_outTypeInfoPtr != nullptr;
	}

	bool OpenVM::GetScriptObjectTypeNoLoad1(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const
	{
		TLSTaskFlagGuard taskFlagGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  typeInfoGuard(vmInterface->typeInfoLock);
		return GetObjectTypeInfoNoLock(a_className, a_outTypeInfoPtr);
	}

	// Weirdly, this one does not have the taskFlag, should investigate
	bool OpenVM::GetScriptObjectTypeNoLoad2(VMTypeID a_typeID, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr) const
	{
		a_outTypeInfoPtr = nullptr;
		BSSpinLockGuard typeInfoGuard(vmInterface->typeInfoLock);

		const auto it = vmInterface->typeIDToObjectType.find(a_typeID);
		if (it != vmInterface->typeIDToObjectType.end()) {
			const auto className = it->second;
			GetObjectTypeInfoNoLock(className, a_outTypeInfoPtr);
		}

		return a_outTypeInfoPtr != nullptr;
	}

	bool OpenVM::GetTypeIDForScriptObject(const BSFixedString& a_className, VMTypeID& a_outTypeID) const
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  typeInfoGuard(vmInterface->typeInfoLock);

		const auto it = vmInterface->objectTypeToTypeID.find(a_className);
		if (it != vmInterface->objectTypeToTypeID.end()) {
			a_outTypeID = it->second;
			return true;
		}

		return false;
	}

	void OpenVM::GetScriptObjectsWithATypeID(BSScrapArray<BSFixedString>& a_classes) const
	{
		BSSpinLockGuard guard(vmInterface->typeInfoLock);

		a_classes.clear();
		a_classes.reserve(vmInterface->objectTypeToTypeID.size());

		for (const auto& [className, typeID] : vmInterface->objectTypeToTypeID) {
			a_classes.push_back(className);
		}
	}

	bool OpenVM::GetParentNativeType(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfoPtr)
	{
		TLSTaskFlagGuard taskFlagGuard(TLSTaskFlagGuard::unk14);
		a_outTypeInfoPtr = nullptr;

		BSSpinLockGuard typeInfoGuard(vmInterface->typeInfoLock);

		BSTSmartPointer<ObjectTypeInfo> typeInfo = nullptr;
		if (!GetOrLoadObjectTypeInfoNoLock(a_className, typeInfo)) {
			return false;
		}

		// The nearest ancestor that is a registered native type, not only the direct parent
		for (auto parent = typeInfo->GetParent(); parent != nullptr; parent = parent->GetParent()) {
			if (vmInterface->objectTypeToTypeID.contains(parent->name)) {
				a_outTypeInfoPtr = BSTSmartPointer(parent);
				return true;
			}
		}
		return false;
	}

	bool OpenVM::TypeIsValid(const BSFixedString& a_className)
	{
		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> typeInfo;
		bool                                          resolved = GetScriptObjectType1(a_className, typeInfo);

		if (resolved && typeInfo != nullptr && typeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
			return true;
		}
		return false;
	}

	bool OpenVM::ReloadType(const char* a_className)
	{
		// DIVERGENCE: Tasklet execution is separated from the VM, so must halt here
		// ReloadType may not need this, it is a pre-caution more than anything
		TaskletExecutionGuard taskletGuard(taskletManager);

		BSSpinLockGuard guard(vmInterface->typeInfoLock);
		vmInterface->linker.allowRelinking = true;

		const BSFixedString className = a_className ? a_className : "";

		bool reloadSuccessful = false;
		if (vmInterface->linker.Process(className)) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			const auto       it = vmInterface->objectTypeMap.find(className);
			reloadSuccessful = it != vmInterface->objectTypeMap.end() &&
			                   it->second != nullptr &&
			                   it->second->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid;
		}

		vmInterface->linker.allowRelinking = false;
		return reloadSuccessful;
	}

	void OpenVM::TasksToJobs(BSJobs::JobList& a_jobList)
	{
		BSSpinLockGuard guard(vmInterface->funcQueueLock);

		for (const auto& task : vmInterface->vmTasks) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk59);
			auto             jobInstance = BSJobs::JobListLocal::JobInstance();
			jobInstance.func = TaskProcess;
			jobInstance.data = task;
			a_jobList.jobList->jobArray.emplace_back(jobInstance);
		}

		vmInterface->vmTasks.clear();
	}

	void OpenVM::CalculateFullReloadList(BSTSet<BSFixedString>& a_changedClasses, BSScrapArray<BSFixedString>& a_reloadList) const
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  typeInfoGuard(vmInterface->typeInfoLock);

		ReloadListBuilder builder(&vmInterface->objectTypeMap, a_changedClasses, a_reloadList);
		builder.BuildNodeTable();

		for (const auto& className : a_changedClasses) {
			builder.VisitClass(className);
		}
	}

	bool OpenVM::CreateObject1(const BSFixedString& a_className, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, BSTSmartPointer<Object>& a_result)
	{
		bool created = CreateObjectWithProperties(a_className, a_propertyMap.size(), a_result);
		if (created) {
			created &= InitObjectProperties(a_result, a_propertyMap, 0);
		}

		return created;
	}

	bool OpenVM::CreateObject2(const BSFixedString& a_className, BSTSmartPointer<Object>& a_result)
	{
		const bool created = CreateObjectWithProperties(a_className, 0, a_result);
		if (created) {
			DispatchObjectInit(a_result);
		}

		return created;
	}

	bool OpenVM::CreateArray1(const TypeInfo& a_arrayTypeInfo, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr)
	{
		BSSpinLockGuard guard(vmInterface->arraysLock);
		TypeInfo        elementType = a_arrayTypeInfo;
		if (elementType.IsArray()) {
			elementType = elementType.GetElementTypeOfArray();
		}
		return CreateArrayNoLock(elementType, a_size, a_arrayPtr);
	}

	bool OpenVM::CreateArray2(const TypeInfo::RawType a_elementTypeID, const BSFixedString& a_className, std::uint32_t a_size, BSTSmartPointer<Array>& a_arrayPtr)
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

		BSSpinLockGuard guard(vmInterface->arraysLock);
		return CreateArrayNoLock(elementType, a_size, a_arrayPtr);
	}

	bool OpenVM::BindNativeMethod(IFunction* a_nativeFunc)
	{
		TLSTaskFlagGuard      taskGuard(TLSTaskFlagGuard::unk17);
		const BSTSmartPointer nativeFunc(a_nativeFunc);
		auto                  className = nativeFunc->GetObjectTypeName();

		BSSpinLockGuard typeGuard(vmInterface->typeInfoLock);

		BSTSmartPointer<ObjectTypeInfo> typeInfo = nullptr;
		const auto                      it = vmInterface->objectTypeMap.find(className);
		if (it != vmInterface->objectTypeMap.end() && it->second != nullptr) {
			typeInfo = it->second;
		} else {
			auto newTypeInfo = new ObjectTypeInfo(className);
			typeInfo = BSTSmartPointer(newTypeInfo);
			vmInterface->objectTypeMap.insert_or_assign(className, typeInfo);
		}

		return typeInfo->BindNativeFunction(nativeFunc.get(), vmInterface->errorLogger);
	}

	void OpenVM::SetCallableFromTasklets1(const char* a_className, const char* a_stateName, const char* a_fnName, bool a_callable)
	{
		const BSFixedString className = a_className ? a_className : "";
		const BSFixedString stateName = a_stateName ? a_stateName : "";
		const BSFixedString functionName = a_fnName ? a_fnName : "";

		BSSpinLockGuard guard(vmInterface->typeInfoLock);
		const auto      it = vmInterface->objectTypeMap.find(className);
		if (it == vmInterface->objectTypeMap.end() || it->second == nullptr) {
			if (stateName.empty()) {
				FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "Type %s does not exist. Function %s in the empty state will not be flagged as callable from tasklets.", className.c_str(), functionName.c_str());
			} else {
				FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "Type %s does not exist. Function %s in state %s will not be flagged as callable from tasklets.", className.c_str(), functionName.c_str(), stateName.c_str());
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

			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "Function %s in state %s on type %s does not exist. Function will not be flagged as callable from tasklets.", functionName.c_str(), stateName.c_str(), className.c_str());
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

			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "Function %s in the empty state on type %s does not exist. Function will not be flagged as callable from tasklets.", functionName.c_str(), className.c_str());
		}
	}

	void OpenVM::SetCallableFromTasklets2(const char* a_className, const char* a_fnName, bool a_callable)
	{
		SetCallableFromTasklets1(a_className, nullptr, a_fnName, a_callable);
	}

	void OpenVM::ForEachBoundObjectVR(const VMHandle a_handle, std::function<RE::BSContainer::ForEachResult(RE::BSScript::Object*, bool)> a_functor)
	{
		BSSpinLockGuard guard(vmInterface->attachedScriptsLock);

		const auto it = vmInterface->attachedScripts.find(a_handle);
		if (it == vmInterface->attachedScripts.end()) {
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

	void OpenVM::ForEachBoundObject(const VMHandle a_handle, IForEachScriptObjectFunctor* a_functor)
	{
		BSSpinLockGuard guard(vmInterface->attachedScriptsLock);

		const auto it = vmInterface->attachedScripts.find(a_handle);
		if (it == vmInterface->attachedScripts.end()) {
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

	bool OpenVM::ObjectHasMemberMethod(Object* a_object, const BSFixedString& a_fnName)
	{
		const BSTSmartPointer           type(a_object->type);
		BSTSmartPointer<ObjectTypeInfo> foundType;
		BSTSmartPointer<IFunction>      foundFunc;

		return GetMemberMethod(type, a_fnName, a_object->currentState, foundType, foundFunc) && foundFunc != nullptr;
	}

	bool OpenVM::FindBoundObject(const VMHandle a_handle, const char* a_className, BSTSmartPointer<Object>& a_result) const
	{
		BSSpinLockGuard guard(vmInterface->attachedScriptsLock);
		return FindBoundObjectNoLock(a_handle, a_className, a_result, false);
	}

	void OpenVM::MoveBoundObjects(const VMHandle a_from, VMHandle a_to)
	{
		if (a_from == a_to) {
			// No work needed
			return;
		}

		BSSpinLockGuard guard(vmInterface->attachedScriptsLock);

		// First, discard a_to's stale contents
		ReleaseAttachedScriptsNoLock(vmInterface->attachedScripts, a_to, false);

		// Second, extract a_from's scripts and move each handle
		auto it = vmInterface->attachedScripts.find(a_from);
		if (it != vmInterface->attachedScripts.end()) {
			auto attachedScriptsToMove = std::move(it->second);
			for (auto& script : attachedScriptsToMove) {
				if (script.get() != nullptr) {
					script.get()->handleRef.ChangeHandle(a_to);
				}
			}
			vmInterface->attachedScripts.erase(it);
			vmInterface->attachedScripts.emplace(a_to, std::move(attachedScriptsToMove));  // move into the map, not copy
		}
	}

	void OpenVM::ResetAllBoundObjects(const VMHandle a_handle)
	{
		if (a_handle == vmInterface->handlePolicy->EmptyHandle()) {
			return;
		}

		BSSpinLockGuard resetGuard(vmInterface->objectResetLock);
		BSSpinLockGuard attachedScriptsGuard(vmInterface->attachedScriptsLock);

		auto it = vmInterface->attachedScripts.find(a_handle);
		if (it != vmInterface->attachedScripts.end()) {
			for (auto& script : it->second) {
				if (script.get() != nullptr && !script.get()->IsPendingReset()) {
					script->LockPendingReset();
					vmInterface->objectsAwaitingReset.emplace_back(script.get());
				}
			}
		}
	}

	bool OpenVM::CastObject(const BSTSmartPointer<Object>& a_fromObjPtr, const BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_toTypeInfoPtr, BSTSmartPointer<Object>& a_toObjPtr)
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
		if (handle == vmInterface->handlePolicy->EmptyHandle()) {
			return false;
		}

		bool objectFound = FindBoundObject(handle, a_toTypeInfoPtr->name.c_str(), a_toObjPtr);
		if (objectFound && a_toObjPtr != nullptr) {
			return true;
		}

		// Third pass: Create a new object for the handle
		VMTypeID typeId{ 0 };
		if (GetTypeIDForScriptObject(a_toTypeInfoPtr->name, typeId) && vmInterface->handlePolicy->HandleIsType(typeId, handle)) {
			bool created = CreateObject2(a_toTypeInfoPtr->name, a_toObjPtr);
			if (created && a_toObjPtr != nullptr) {
				vmInterface->objectBindPolicy->BindObject(a_toObjPtr, handle);
				return true;
			}
		}

		return false;
	}

	bool OpenVM::SetPropertyValue(BSTSmartPointer<Object>& a_obj, const char* a_propertyName, Variable& a_setVal)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		if (a_obj == nullptr) {
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, R"(Cannot set property "%s" on a None object.)", a_propertyName);
			return false;
		}

		BSTSmartPointer<ObjectTypeInfo> owningType = nullptr;
		PropertyTypeInfo                propertyInfo{};

		if (a_obj->type == nullptr || !a_obj->type->GetPropertyInfo(a_propertyName, owningType, propertyInfo)) {
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "%s does not have a property named %s.", a_obj->type->GetName(), a_propertyName);
			return false;
		}

		if (propertyInfo.permissions == PropertyTypeInfo::Permissions::kReadOnly) {
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "Property %s on object %s is read-only, cannot set a value.", a_propertyName, a_obj->type->GetName());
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
				FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "The type of property %s on object %s does not match the passed-in type.", a_propertyName, a_obj->type->GetName());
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

	bool OpenVM::GetPropertyValue(BSTSmartPointer<Object>& a_obj, const char* a_propertyName, BSTSmartPointer<IStackCallbackFunctor>& a_callback)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		if (a_obj == nullptr) {
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, R"(Cannot get property "%s" on a None object.)", a_propertyName);
			return false;
		}

		BSTSmartPointer<ObjectTypeInfo> owningType = nullptr;
		PropertyTypeInfo                propertyInfo{};

		if (a_obj->type == nullptr || !a_obj->type->GetPropertyInfo(a_propertyName, owningType, propertyInfo)) {
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "%s does not have a property named %s.", a_obj->type->GetName(), a_propertyName);
			return false;
		}

		if (propertyInfo.permissions == PropertyTypeInfo::Permissions::kWriteOnly) {
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "Property %s on object %s is write-only, cannot obtain a value.", a_propertyName, a_obj->type->GetName());
			return false;
		}

		const BSFixedString   propertyName(a_propertyName ? a_propertyName : "");
		ZeroFunctionArguments args;  // the engine's ZeroArguments

		return DispatchPropertyCall(true, a_obj, propertyName, &args, a_callback);
	}

	bool OpenVM::GetVariableValue1(const BSTSmartPointer<Object>& a_obj, const std::uint32_t a_index, Variable& a_out) const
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

	bool OpenVM::GetVariableValue2(VMHandle a_handle, const BSFixedString& a_className, std::int32_t a_variableIndex, Variable& a_out) const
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

	void OpenVM::SendEvent(VMHandle a_handle, const BSFixedString& a_eventName, IFunctionArguments* a_args)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		std::vector<BSTSmartPointer<Object>> targetObjects;
		{
			BSSpinLockGuard attachedScriptGuard(vmInterface->attachedScriptsLock);
			auto            it = vmInterface->attachedScripts.find(a_handle);
			if (it == vmInterface->attachedScripts.end()) {
				return;
			}

			for (const auto& object : it->second) {
				targetObjects.emplace_back(object.get());
			}
		}

		// callback is not used here
		BSTSmartPointer<IStackCallbackFunctor> callback = nullptr;
		for (auto& object : targetObjects) {
			DispatchMethodCall1(object, a_eventName, a_args, callback);
		}
	}

	void OpenVM::SendEventAll(const BSFixedString& a_eventName, IFunctionArguments* a_args)
	{
		BSSpinLockGuard guard(vmInterface->attachedScriptsLock);

		for (const auto& [handle, scripts] : vmInterface->attachedScripts) {
			SendEvent(handle, a_eventName, a_args);
		}
	}

	bool OpenVM::DispatchStaticCall(const BSFixedString& a_className, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		BSTSmartPointer<ObjectTypeInfo> type = nullptr;
		if (!GetScriptObjectType1(a_className, type)) {
			return false;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		BSTSmartPointer<IFunction> method = nullptr;

		// DIVERGENCE: Skyrim does not check the lookup result and crashes when the function is not found
		type->LookupDeclaredStaticFunction(a_fnName, method, true);
		if (method == nullptr) {
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "error: Static function %s not found on object %s, call ignored.", a_fnName.c_str(), a_className.c_str());
			return false;
		}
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
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "error: Unable to call static function %s on object %s due to stack creation failure or queue full, call ignored.",
				a_fnName.c_str(), a_className.c_str());
			CleanupStack(stack);
			return false;
		}
		return true;
	}

	bool OpenVM::DispatchMethodCall1(BSTSmartPointer<Object>& a_obj, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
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
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "error: Unable to call member function %s on object %s due to stack creation failure or queue full, call ignored.",
				a_fnName.c_str(), type->name.c_str());
			CleanupStack(stack);
			return false;
		}
		return true;
	}

	bool OpenVM::DispatchMethodCall2(VMHandle a_handle, const BSFixedString& a_className, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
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

	bool OpenVM::DispatchUnboundMethodCall(VMHandle a_handle, void* unk, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		const auto unknownUnkType = *reinterpret_cast<UnboundInfo**>(unk);
		if (!TypeCanBeBound(unknownUnkType->className, a_handle)) {
			return false;
		}

		BSTSmartPointer<Object> boundObject = nullptr;
		{
			BSSpinLockGuard guard(vmInterface->queuedUnbindLock);

			bool foundUnbind = false;
			for (auto& queuedUnbind : vmInterface->queuedUnbinds) {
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
					vmInterface->objectBindPolicy->Unk_0A(a_handle, boundObject, unk);
					TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk18);
					vmInterface->queuedUnbinds.push_back({ .obj = boundObject, .refCount = 1 });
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

	bool OpenVM::IsWaitingOnLatent(const VMStackID a_stackID) const
	{
		BSSpinLockGuard guard(vmInterface->runningStacksLock);
		return vmInterface->waitingLatentReturns.contains(a_stackID);
	}

	void OpenVM::ReturnFromLatent(VMStackID a_stackID, const Variable& a_val)
	{
		BSSpinLockGuard guard(vmInterface->runningStacksLock);

		auto it = vmInterface->allRunningStacks.find(a_stackID);
		if (it == vmInterface->allRunningStacks.end()) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "error: Received a latent return for stack %d, but stack is no longer running - ignoring.", a_stackID);
			return;
		}

		const auto stack = it->second;

		// A new iterator, not a reassignment of `it`: the BSTHashMap iterators assert that they stay in one map
		const auto waitingIt = vmInterface->waitingLatentReturns.find(a_stackID);
		if (waitingIt == vmInterface->waitingLatentReturns.end()) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostError(vmInterface->errorLogger, stack.get(), Severity::kError, "Received a latent return for stack %d, but stack is not waiting on a latent - ignoring.", a_stackID);
			return;
		}

		auto waitingStack = waitingIt->second;
		vmInterface->waitingLatentReturns.erase(waitingIt);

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

		// DIVERGENCE: Do not wake waiters here, the caller's locks and `runningStacksLock` may be held. The `Update` sweep wakes them
		AttemptFunctionReturn(stack, true, false, false);
	}

	ErrorLogger*           OpenVM::GetErrorLogger() { return vmInterface->errorLogger; }
	IObjectHandlePolicy*   OpenVM::GetObjectHandlePolicy1() { return vmInterface->handlePolicy; }
	IObjectHandlePolicy*   OpenVM::GetObjectHandlePolicy2() const { return vmInterface->handlePolicy; }
	ObjectBindPolicy*      OpenVM::GetObjectBindPolicy1() { return vmInterface->objectBindPolicy; }
	ObjectBindPolicy*      OpenVM::GetObjectBindPolicy2() const { return vmInterface->objectBindPolicy; }
	ISavePatcherInterface* OpenVM::GetSavePatcherInterface() { return vmInterface->savePatcherInterface; }

	void OpenVM::RegisterForLogEvent(BSTEventSink<LogEvent>* logEventSink)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		vmInterface->errorLogger->AddEventSink(logEventSink);
	}

	// TODO: Uses TLS for some thread-local change. Reverse what this flag even means
	void OpenVM::UnregisterForLogEvent(BSTEventSink<LogEvent>* logEventSink)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		vmInterface->errorLogger->RemoveEventSink(logEventSink);
	}

	// TODO: Uses TLS for some thread-local change. Reverse what this flag even means
	void OpenVM::RegisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		vmInterface->AddEventSink(statsEventSink);
	}

	// TODO: Uses TLS for some thread-local change. Reverse what this flag even means
	void OpenVM::UnregisterForStatsEvent(BSTEventSink<StatsEvent>* statsEventSink)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		vmInterface->RemoveEventSink(statsEventSink);
	}

	VMHandle OpenVM::GetBoundHandle(const BSTSmartPointer<Object>& a_objPtr) const
	{
		if (a_objPtr != nullptr) {
			return a_objPtr->GetHandle();
		}
		return vmInterface->handlePolicy->EmptyHandle();
	}

	bool OpenVM::TypeCanBeBound(const BSFixedString& a_className, const VMHandle a_handle)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);

		if (a_handle == vmInterface->handlePolicy->EmptyHandle()) {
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
				return vmInterface->handlePolicy->HandleIsType(typeId, a_handle);
			}
			typeToCheck = typeToCheck->GetParent();
		}

		return false;
	}

	void OpenVM::BindObject(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded)
	{
		if (a_objPtr == nullptr) {
			return;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);
		HandleLoadedBinding(a_objPtr, a_handle, a_diskLoaded);

		bool typeMatches = false;
		auto typeInfo = a_objPtr->type.get();
		if (typeInfo == nullptr) {
			a_objPtr->handleRef.ChangeHandle(vmInterface->handlePolicy->EmptyHandle());
			return;
		}

		while (typeInfo != nullptr) {
			if (VMTypeID typeId = 0; GetTypeIDForScriptObject(typeInfo->name, typeId)) {
				typeMatches = vmInterface->handlePolicy->HandleIsType(typeId, a_handle);
			}

			if (typeMatches) {
				break;
			}

			typeInfo = typeInfo->GetParent();
		}

		if (!typeMatches) {
			a_objPtr->handleRef.ChangeHandle(vmInterface->handlePolicy->EmptyHandle());
		}
	}

	void OpenVM::HandleLoadedBinding(BSTSmartPointer<Object>& a_objPtr, VMHandle a_handle, bool a_diskLoaded)
	{
		if (a_objPtr == nullptr) {
			return;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);
		BSSpinLockGuard  scriptLock(vmInterface->attachedScriptsLock);

		// First, erase object from existing VMHandle
		const auto currentHandle = a_objPtr->GetHandle();
		auto       it = vmInterface->attachedScripts.find(currentHandle);
		if (it != vmInterface->attachedScripts.end()) {
			auto& currentScripts = it->second;
			for (auto& script : currentScripts) {
				if (script.get() == a_objPtr.get()) {
					currentScripts.erase(&script);
					break;
				}
			}
			if (currentScripts.empty()) {
				vmInterface->attachedScripts.erase(it);
			}
		}

		// Second, get or create the new VMHandle script array. Not a reassignment of `it`: the emplace can rehash, and a BSTHashMap iterator asserts that its end stays the same
		const auto existingIt = vmInterface->attachedScripts.find(a_handle);
		const auto handleIt = existingIt != vmInterface->attachedScripts.end() ? existingIt : vmInterface->attachedScripts.emplace(a_handle, BSTSmallSharedArray<AttachedScript>()).first;

		// Third, push the new object and move handles
		auto& handleScripts = handleIt->second;

		const auto newScript = AttachedScript(a_objPtr, a_diskLoaded);
		handleScripts.push_back(newScript);

		a_objPtr->handleRef.ChangeHandle(a_handle);
	}

	void OpenVM::RemoveAllBoundObjects(const VMHandle a_handle)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk18);
		BSSpinLockGuard  scriptGuard(vmInterface->attachedScriptsLock);

		ReleaseAttachedScriptsNoLock(vmInterface->attachedScripts, a_handle, false);
	}

	void OpenVM::RemoveAllDiskLoadedBoundObjects(const VMHandle a_handle)
	{
		BSSpinLockGuard scriptGuard(vmInterface->attachedScriptsLock);
		const auto&     scripts = vmInterface->attachedScripts.find(a_handle);
		if (scripts == vmInterface->attachedScripts.end()) {
			return;
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk18);

		ReleaseAttachedScriptsNoLock(vmInterface->attachedScripts, a_handle, true);
	}

	void OpenVM::HandleCObjectDeletion(const VMHandle a_handle)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  scriptGuard(vmInterface->attachedScriptsLock);

		auto it = vmInterface->attachedScripts.find(a_handle);
		if (it == vmInterface->attachedScripts.end()) {
			return;
		}

		const auto emptyHandle = vmInterface->handlePolicy->EmptyHandle();

		const auto& scripts = it->second;
		for (auto& script : scripts) {
			if (script.get() == nullptr) {
				continue;
			}
			// Someone still holding claim to this object, await cleanup
			if (script->handleRef.GetRefCount() > 1) {
				script.get()->handleRef.ChangeHandle(emptyHandle);
				vmInterface->objectsAwaitingCleanup.emplace_back(script.get());
			}
		}

		vmInterface->attachedScripts.erase(it);
	}

	void OpenVM::UnbindObject(const BSTSmartPointer<Object>& a_objPtr)
	{
		if (a_objPtr == nullptr) {
			return;
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk18);

		bool objectQueued = false;
		{
			BSSpinLockGuard guard(vmInterface->queuedUnbindLock);
			for (auto& unbind : vmInterface->queuedUnbinds) {
				if (unbind.obj == a_objPtr) {
					unbind.refCount--;
					if (unbind.refCount == 0) {
						vmInterface->queuedUnbinds.erase(&unbind);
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
			BSSpinLockGuard typeInfoGuard(vmInterface->typeInfoLock);
			if (!std::ranges::contains(vmInterface->typesToUnload, type)) {
				vmInterface->typesToUnload.push_back(type);
			}
		}

		const VMHandle emptyHandle = vmInterface->handlePolicy->EmptyHandle();
		const VMHandle objHandle = a_objPtr->GetHandle();
		if (objHandle == emptyHandle) {
			return;
		}

		BSSpinLockGuard scriptGuard(vmInterface->attachedScriptsLock);

		if (const auto it = vmInterface->attachedScripts.find(objHandle); it != vmInterface->attachedScripts.end()) {
			auto& scripts = it->second;
			for (auto& script : scripts) {
				if (script.get() == a_objPtr.get()) {
					scripts.erase(&script);
					break;
				}
			}
			if (scripts.empty()) {
				vmInterface->attachedScripts.erase(it);
			}
		}

		a_objPtr->handleRef.ChangeHandle(emptyHandle);
		vmInterface->objectsAwaitingCleanup.push_back(a_objPtr);
	}

	bool OpenVM::CreateObjectWithProperties(const BSFixedString& a_className, std::uint32_t a_numProperties, BSTSmartPointer<Object>& a_objPtr)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);

		a_objPtr = nullptr;

		BSTSmartPointer<RE::BSScript::ObjectTypeInfo> type = nullptr;
		bool                                          success = GetScriptObjectType1(a_className, type);

		if (!success) {
			return false;
		}

		a_objPtr = Object::Create(type, vmInterface->handlePolicy, a_numProperties);
		vmInterface->objectBindPolicy->BindObject(a_objPtr, vmInterface->handlePolicy->EmptyHandle());
		a_objPtr->Initialize();

		return true;
	}

	bool OpenVM::InitObjectProperties(BSTSmartPointer<Object>& a_objPtr, BSTScrapHashMap<BSFixedString, Variable>& a_propertyMap, std::uint32_t a_numExtraDecrements)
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
				FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kWarning, "%s does not have a property named %s, property skipped.", type->GetName(), propertyName.c_str());
				DecrementPropsToInit(*a_objPtr);
				continue;
			}

			if (propertyTypeInfo.permissions == PropertyTypeInfo::Permissions::kReadOnly) {
				FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kWarning, "Property %s on object %s is read-only, property skipped.", propertyName.c_str(), type->GetName());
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
				FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kWarning, "The type of property %s on object %s does not match the passed-in type at creation, property skipped.", propertyName.c_str(), type->GetName());
				DecrementPropsToInit(*a_objPtr);
				continue;
			}

			if (propertyTypeInfo.autoVarIndex != -1) {
				// Auto property: write straight into its backing variable
				if (!a_objPtr->valid) {
					FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "error: Cannot set property %s on object %s because the object is flagged as invalid, property skipped.",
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
				FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "error: Unable to call the setter for property %s on object %s due to stack creation failure or queue full, property skipped.",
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

	bool OpenVM::SaveGame(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool a_bForceResetState)
	{
		// DIVERGENCE: Tasklet execution is separated from the VM, so must halt here
		// SaveGame normally runs after all stacks are frozen, which effectively halts tasklet execution in both engines.
		// This guard is more of a fail-safe just in case
		TaskletExecutionGuard taskletGuard(taskletManager);
		PrepareForSave();

		const auto errorLogger = vmInterface->errorLogger;

		constexpr std::uint16_t kSaveVersion = 6;

		// Section 0: header, the original's inlined `Write<u16>` (byte swap, virtual `Write` or the write buffer), which `BSStorage::WriteValue` replicates
		if (a_wrapper->WriteValue(kSaveVersion) != BSStorageDefs::ErrorCode::kSuccess) {
			return false;
		}

		// Section 1: (re)build the writable tables if needed
		if (a_bForceResetState || vmInterface->scriptCount == 0 || vmInterface->arrayCount == 0 ||
			vmInterface->writableStringTable.stringArray == nullptr || vmInterface->writableStringTable.stringArray->count == 0 ||
			vmInterface->writeableTypeTable.typeTable == nullptr || vmInterface->writeableTypeTable.typeTable->empty()) {
			PrepareSaveTables();
		}

		// Section 2: string + type tables
		bool ok = Storage::As<Storage::BSScript::WritableStringTable>(vmInterface->writableStringTable).Write(a_wrapper);
		if (ok) {
			if (!Storage::As<Storage::BSScript::WritableTypeTable>(vmInterface->writeableTypeTable).Write(vmInterface->writableStringTable, a_wrapper)) {
				ok = false;
				errorLogger->PostErrorImpl("Failed to write type table for internal VM save data", Severity::kError);
			}
		} else {
			errorLogger->PostErrorImpl("Failed to write string table for internal VM save data", Severity::kError);
		}

		// Section 3: attached scripts, running stacks, arrays (guards release in reverse: arrays, running, attached)
		{
			BSSpinLockGuard attachedGuard(vmInterface->attachedScriptsLock);
			BSSpinLockGuard runningGuard(vmInterface->runningStacksLock);
			BSSpinLockGuard arraysGuard(vmInterface->arraysLock);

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
			BSSpinLockGuard guard(vmInterface->funcQueueLock);
			ok = ok && WriteFunctionMessages(a_wrapper);
		}

		// Section 5: suspended stacks
		{
			BSSpinLockGuard guard(vmInterface->suspendQueueLock);
			ok = ok && WriteSuspendedStacks(a_wrapper);
		}

		// Section 6: frozen stacks. The original writes the count and then only the head stack's ID (no loop seen in the decompiled code)
		{
			BSSpinLockGuard guard(vmInterface->frozenStacksLock);
			if (ok) {
				ok = a_wrapper->WriteValue<std::uint32_t>(vmInterface->frozenStacksCount) == BSStorageDefs::ErrorCode::kSuccess;
				if (ok && vmInterface->frozenStacksCount > 0) {
					ok = a_wrapper->WriteValue<std::uint32_t>(vmInterface->frozenStacks->stackID) == BSStorageDefs::ErrorCode::kSuccess;
				}
			}
		}

		// Section 7: objects awaiting reset, as a count and then each object's save ID
		{
			BSSpinLockGuard guard(vmInterface->objectResetLock);
			if (ok) {
				ok = a_wrapper->WriteValue<std::uint32_t>(vmInterface->objectsAwaitingReset.size()) == BSStorageDefs::ErrorCode::kSuccess;
			}
			for (std::uint32_t i = 0; ok && i < vmInterface->objectsAwaitingReset.size(); ++i) {
				ok = a_wrapper->WriteValue<std::uint64_t>(GetObjectSaveID(vmInterface->objectsAwaitingReset[i].get())) == BSStorageDefs::ErrorCode::kSuccess;
			}
		}

		// Section 8: queued unbinds, always runs the lock, the write only while everything succeeded
		{
			BSSpinLockGuard guard(vmInterface->queuedUnbindLock);
			if (ok) {
				ok = WriteQueuedUnbinds(a_wrapper);
			}
		}

		return ok;
	}

	namespace
	{
		Storage::LoadContext MakeLoadContext(OpenVM& a_vm, VMInterface& a_vmInterface, LoadStorageWrapper* a_wrapper);
	}

	bool OpenVM::LoadGame(LoadStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool* a_loadOk, bool* a_saveInvalid)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		// DIVERGENCE: Tasklet execution is separated from the VM, so must halt here
		// LoadGame normally loads the freeze state from the save, which in effect has all stacks paused anyway
		// This guard is more of a fail-safe just in case
		TaskletExecutionGuard taskletGuard(taskletManager);

		// DIVERGENCE: Only this version loads, the one SE, AE and VR write. The original also loads older ones, through readers that handle the layouts of the versions
		// before 6 (32 bit handles before 5, no queued unbinds before 4, no arrays before 3, 16 bit string indices before 6)
		constexpr std::uint16_t kSaveVersion = 6;

		const auto context = MakeLoadContext(*this, *vmInterface, a_wrapper);

		// The readable tables are cleared on every way out, the invalid and unsupported saves included
		struct ReadableTablesCleanup
		{
			VMInterface& target;

			~ReadableTablesCleanup()
			{
				Storage::As<Storage::BSScript::ReadableStringTable>(target.readableStringTable).Clear();
				Storage::As<Storage::BSScript::ReadableTypeTable>(target.readableTypeTable).Destroy();
			}
		};
		const ReadableTablesCleanup tablesCleanup{ *vmInterface };

		// Header: the version of the VM save. A failed read leaves it at 0
		vmInterface->saveGameVersion = 0;
		std::uint16_t version = 0;
		const bool    headerRead = a_wrapper->ReadValue(version) == ErrorCode::kSuccess;
		if (headerRead) {
			vmInterface->saveGameVersion = version;
		}

		if (!headerRead || vmInterface->saveGameVersion == 0xFFFF) {
			*a_saveInvalid = true;
			vmInterface->errorLogger->PostErrorImpl("VM tried to load save flagged as invalid. Ignoring load request.", Severity::kError);
			return false;
		}
		*a_saveInvalid = false;

		const std::uint16_t saveVersion = vmInterface->saveGameVersion;
		if (saveVersion > kSaveVersion) {
			char message[0x400];
			std::snprintf(message, sizeof(message), "VM Save file version number is too new. Expected %u or lower, found %u", static_cast<unsigned>(kSaveVersion), static_cast<unsigned>(saveVersion));
			vmInterface->errorLogger->PostErrorImpl(message, Severity::kError);
			return false;
		}
		if (saveVersion < kSaveVersion) {
			char message[0x400];
			std::snprintf(message, sizeof(message), "VM Save file version number is too old. Expected %u, found %u", static_cast<unsigned>(kSaveVersion), static_cast<unsigned>(saveVersion));
			vmInterface->errorLogger->PostErrorImpl(message, Severity::kError);
			return false;
		}

		// Section 1 and 2: string table, then type table. A failure does not end the load, it only keeps the sections below from being read
		bool ok = Storage::As<Storage::BSScript::ReadableStringTable>(vmInterface->readableStringTable).Init(a_wrapper, StringIndexSize::kLarge);
		if (ok) {
			if (!Storage::As<Storage::BSScript::ReadableTypeTable>(vmInterface->readableTypeTable).Read(context)) {
				ok = false;
				vmInterface->errorLogger->PostErrorImpl("Failed to load type table for internal VM save data", Severity::kError);
			}
		} else {
			vmInterface->errorLogger->PostErrorImpl("Failed to load string table for internal VM save data", Severity::kError);
		}

		// The stacks that owned an object awaiting reset when the game was saved, found by `ReadObjects`. Vanilla keeps them in a scrap set
		std::unordered_set<VMStackID> pendingResetOwners;

		// Section 3: attached scripts, running stacks, arrays (guards release in reverse: arrays, running, attached). The tables first, then the data of what they list
		{
			BSSpinLockGuard attachedGuard(vmInterface->attachedScriptsLock);
			BSSpinLockGuard runningGuard(vmInterface->runningStacksLock);
			BSSpinLockGuard arraysGuard(vmInterface->arraysLock);

			std::uint32_t objectCount = 0;
			std::uint32_t arrayCount = 0;
			std::uint32_t stackCount = 0;

			ok = ok &&
			     ReadObjectTable(a_wrapper, a_handle, &objectCount, a_loadOk) &&
			     ReadArrayTable(a_wrapper, &arrayCount, a_loadOk) &&
			     ReadStackTable(a_wrapper, &stackCount, a_loadOk) &&
			     ReadObjects(a_wrapper, objectCount, a_loadOk, pendingResetOwners) &&
			     ReadArrays(a_wrapper, arrayCount, a_loadOk) &&
			     ReadStacks(a_wrapper, stackCount, a_loadOk);
		}

		// Section 4: function message queue
		{
			BSSpinLockGuard guard(vmInterface->funcQueueLock);
			ok = ok && ReadFunctionMessages(a_wrapper, a_loadOk);
		}

		// Section 5: suspended stacks, the ones waiting to be suspended and then the ones waiting to be resumed
		{
			BSSpinLockGuard guard(vmInterface->suspendQueueLock);
			ok = ok &&
			     ReadSuspendedStacks(a_wrapper, vmInterface->stacksToSuspend, vmInterface->stacksToSuspendOverflow, a_loadOk) &&
			     ReadSuspendedStacks(a_wrapper, vmInterface->stacksToResume, vmInterface->stacksToResumeOverflow, a_loadOk);
		}

		// Section 6: frozen stacks. The count and the ID of the head stack only (the others are linked by the stacks themselves)
		{
			BSSpinLockGuard guard(vmInterface->frozenStacksLock);

			std::uint32_t count = 0;
			ok = ok && a_wrapper->ReadValue(count) == ErrorCode::kSuccess;
			if (ok) {
				vmInterface->frozenStacksCount = count;
				if (count > 0) {
					std::uint32_t headID = 0;
					if (a_wrapper->ReadValue(headID) != ErrorCode::kSuccess) {
						ok = false;
					} else {
						const bool found = GetStackByID(headID, vmInterface->frozenStacks);
						*a_loadOk = found && *a_loadOk;
					}
				}
			}
		}

		// Section 7: objects awaiting reset, as a count and then each object's handle
		{
			BSSpinLockGuard guard(vmInterface->objectResetLock);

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
					vmInterface->objectsAwaitingReset.push_back(object);
				}
			}
		}

		// Section 8: queued unbinds
		{
			BSSpinLockGuard guard(vmInterface->queuedUnbindLock);
			ok = ok && ReadQueuedUnbinds(a_wrapper, a_loadOk);
		}

		if (!pendingResetOwners.empty()) {
			SuspendPendingResetOwners(pendingResetOwners);
		}

		return ok;
	}

	void OpenVM::MarkSaveInvalid(BSStorage* a_storage)
	{
		// A save version of 0xFFFF is what a load takes as an invalid save. The result of the write is not checked, like the original
		a_storage->WriteValue<std::uint16_t>(0xFFFF);
	}

	std::uint16_t OpenVM::GetSaveGameVersion()
	{
		return vmInterface->saveGameVersion;
	}

	void OpenVM::CleanupSave()
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		vmInterface->scriptCount = 0;
		vmInterface->arrayCount = 0;
		Storage::As<Storage::BSScript::WritableStringTable>(vmInterface->writableStringTable).Clear();
		Storage::As<Storage::BSScript::WritableTypeTable>(vmInterface->writeableTypeTable).Clear();
	}

	// TODO: Maybe named CleanupLoad?
	void OpenVM::CleanupObjects()
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  guard(vmInterface->objectLock);

		vmInterface->objectTable.clear();
		vmInterface->arrayTable.clear();

		ProcessArrayCleanup(0.0f);
	}

	void OpenVM::DropAllRunningData()
	{
		// DIVERGENCE: Tasklet manager runs VM tasks independently of framerate or other barriers, so we must manually stop them here
		TaskletExecutionGuard taskletGuard(taskletManager);
		taskletManager.ClearAllTasks();

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		vmInterface->vmTasks.clear();

		{
			BSSpinLockGuard guard(vmInterface->funcQueueLock);
			FunctionMessage emptyFunctionMessage{};
			while (vmInterface->funcMsgQueue.Pop(&emptyFunctionMessage)) {}
			vmInterface->overflowFuncMsgs.clear();
			vmInterface->overflowFuncMsgs.shrink_to_fit();
			vmInterface->uiWaitingFunctionMessages = 0;
		}

		{
			BSSpinLockGuard guard(vmInterface->suspendQueueLock);
			SuspendedStack  emptySuspendStack{};
			while (vmInterface->stacksToResume->Pop(&emptySuspendStack)) {}
			vmInterface->stacksToResumeOverflow->clear();
			vmInterface->stacksToResumeOverflow->shrink_to_fit();
			while (vmInterface->stacksToSuspend->Pop(&emptySuspendStack)) {}
			vmInterface->stacksToSuspendOverflow->clear();
			vmInterface->stacksToSuspendOverflow->shrink_to_fit();

			// DIVERGENCE: SuspendedStackManager will hold the vast majority of suspended stacks, they must be cleared here
			suspendedStackManager.ExtractAllSuspendedStacks();  // Local vector will go out of scope and self-clean
		}

		{
			BSSpinLockGuard guard(vmInterface->runningStacksLock);
			for (auto& [stackID, stack] : vmInterface->allRunningStacks) {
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
			vmInterface->allRunningStacks.clear();
			vmInterface->waitingLatentReturns.clear();
			vmInterface->nextStackID = 0;
		}

		{
			BSSpinLockGuard guard(vmInterface->frozenStacksLock);
			auto            frozenStack = vmInterface->frozenStacks;
			while (frozenStack != nullptr) {
				const auto nextFrozenStack = frozenStack->nextStack;
				frozenStack->nextStack = nullptr;
				frozenStack = nextFrozenStack;
			}
			vmInterface->frozenStacks = nullptr;
			vmInterface->frozenStacksCount = 0;
		}

		{
			BSSpinLockGuard       guard(vmInterface->attachedScriptsLock);
			std::vector<VMHandle> handles;
			for (auto& [handle, _] : vmInterface->attachedScripts) {
				handles.push_back(handle);
			}
			for (const auto& handle : handles) {
				ReleaseAttachedScriptsNoLock(vmInterface->attachedScripts, handle, false);
			}

			vmInterface->attachedScripts.clear();

			// In theory, a released object could append more objects to the awaiting cleanup
			// so we must iterate manually assuming the size and iterator could change at any step
			for (std::uint32_t i = 0; i < vmInterface->objectsAwaitingCleanup.size(); i++) {
				const BSTSmartPointer<Object> object = vmInterface->objectsAwaitingCleanup[i];
				if (object != nullptr) {
					object->ReleaseProperties();
				}
			}
			vmInterface->objectsAwaitingCleanup.clear();
			vmInterface->objectsAwaitingCleanup.shrink_to_fit();
		}

		{
			BSSpinLockGuard guard(vmInterface->objectResetLock);
			vmInterface->objectsAwaitingReset.clear();
			vmInterface->objectsAwaitingReset.shrink_to_fit();
		}

		{
			BSSpinLockGuard guard(vmInterface->arraysLock);
			// Vanilla iterates by raw index to safely re-check size/pointer each step
			// From current RE knowledge and engine source code, arrays should
			// not be modified as a result of freeing variables here (only `ProcessArrayCleanup` is known to erase in arrays)
			// Just in case, we will also safely re-check
			for (std::uint32_t i = 0; i < vmInterface->arrays.size(); i++) {
				const auto array = vmInterface->arrays[i];
				if (array != nullptr) {
					// TODO: Should this be built into the array?
					for (auto& var : *array) {
						var = Variable(var.GetType());
					}
				}
			}
			vmInterface->arrays.clear();
			vmInterface->arrays.shrink_to_fit();
		}

		{
			BSSpinLockGuard guard(vmInterface->queuedUnbindLock);
			vmInterface->queuedUnbinds.clear();
			vmInterface->queuedUnbinds.shrink_to_fit();
		}
	}

	std::uint64_t OpenVM::GetObjectSaveID(Object* a_obj) { return reinterpret_cast<std::uint64_t>(a_obj); }
	void          OpenVM::Unk_09() {}  // nullsub
	bool          OpenVM::GetSavedObject(VMHandle a_handle, BSTSmartPointer<Object>& a_out)
	{
		BSSpinLockGuard guard(vmInterface->objectLock);
		a_out = nullptr;
		const auto it = vmInterface->objectTable.find(a_handle);
		if (it != vmInterface->objectTable.end()) {
			a_out = it->second;
			return true;
		}
		return false;
	}

	std::uint64_t OpenVM::GetArraySaveID(Array* a_array) { return reinterpret_cast<std::uint64_t>(a_array); }
	void          OpenVM::Unk_0C() {}  // nullsub
	bool          OpenVM::GetSavedArray(const VMHandle a_handle, BSTSmartPointer<Array>& a_out)
	{
		BSSpinLockGuard guard(vmInterface->objectLock);
		a_out = nullptr;
		const auto it = vmInterface->arrayTable.find(a_handle);
		if (it != vmInterface->arrayTable.end()) {
			a_out = it->second;
			return true;
		}
		return false;
	}

	bool OpenVM::ReadVMHandle(LoadStorageWrapper* a_wrapper, VMHandle& a_outHandle)
	{
		// DIVERGENCE: Only the 64 bit handles of version 5 and up saves are read. The original reads a 32 bit handle from older saves
		a_outHandle = 0;

		std::uint64_t handle = 0;
		if (a_wrapper->ReadValue(handle) != BSStorageDefs::ErrorCode::kSuccess) {
			return false;
		}
		a_outHandle = handle;
		return true;
	}

	bool OpenVM::GetStackByID(const VMStackID a_stackID, BSTSmartPointer<Stack>& a_out)
	{
		BSSpinLockGuard guard(vmInterface->runningStacksLock);
		a_out = nullptr;

		const auto it = vmInterface->allRunningStacks.find(a_stackID);
		if (it != vmInterface->allRunningStacks.end()) {
			a_out = it->second;
			return true;
		}
		return false;
	}

	WritableStringTable*       OpenVM::GetWritableStringTable() { return &vmInterface->writableStringTable; }
	const WritableStringTable* OpenVM::GetWritableStringTable2() { return GetWritableStringTable(); }
	ReadableStringTable*       OpenVM::GetReadableStringTable() { return &vmInterface->readableStringTable; }
	WritableTypeTable*         OpenVM::GetWritableTypeTable() { return &vmInterface->writeableTypeTable; }
	const WritableTypeTable*   OpenVM::GetWritableTypeTable2() { return &vmInterface->writeableTypeTable; }
	ReadableTypeTable*         OpenVM::GetReadableTypeTable() { return &vmInterface->readableTypeTable; }

	bool OpenVM::CreateEmptyTasklet(Stack* a_stack, BSTSmartPointer<RE::BSScript::Internal::CodeTasklet>& a_outTasklet)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk15);

		const auto tasklet = reinterpret_cast<RE::BSScript::Internal::CodeTasklet*>(new CodeTasklet(a_stack, vmInterface->AsVanillaVM(), vmInterface->errorLogger));
		a_outTasklet = BSTSmartPointer(tasklet);
		return true;
	}

	void OpenVM::DumpRunningStacksToLog()
	{
		// DIVERGENCE: Tasklet manager runs VM tasks independently of framerate or other barriers, so we must manually stop them here before printing state
		TaskletExecutionGuard guard(taskletManager);

		// Original: BSTScrapSet<VMStackID> on the thread scrap heap
		std::unordered_set<VMStackID> dumpedStacks;

		// Zero-frame stacks are calls that haven't started: dump them with their pending call and remember them
		// so the running-stacks pass skips them. Stacks that already have frames are left to that pass.
		const auto dumpIfPending = [&](Stack* a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query) {
			if (a_stack->frames == 0) {
				dumpedStacks.insert(a_stack->stackID);
				DumpStackDebugInfo(a_stack, a_query.get(), vmInterface->errorLogger);  // CALL(REL::VariantID(97754, 104492, 0x129bd90).offset(), void, Stack*, const BSTSmartPointer<IFuncCallQuery>&, ErrorLogger*)(a_stack, a_query, errorLogger);  // Stack::DumpDebugInfo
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
			BSSpinLockGuard queueGuard(vmInterface->funcQueueLock);

			for (auto& message : vmInterface->funcMsgQueue.Locked()) {
				if (message.type == FunctionMessage::Type::kCall) {
					dumpIfPending(message.stack.get(), message.funcQuery);
				}
			}

			for (auto& message : vmInterface->overflowFuncMsgs) {
				if (message.type == FunctionMessage::Type::kCall) {
					dumpIfPending(message.stack.get(), message.funcQuery);
				}
			}
		}

		{
			// DIVERGENCE: SuspendedStackManager must also be accounted for here
			auto suspendedStacks = suspendedStackManager.ExtractAllSuspendedStacks();
			for (auto& suspendedStack : suspendedStacks) {
				dumpIfPending(suspendedStack.stack.get(), suspendedStack.funcCallQuery);
				// Re-insert back into the manager. We don't have the original suspension information, so we'll let `Update` naturally move the stacks back
				// to their right place in the manager over the next few frames
				suspendedStackManager.SuspendStack(suspendedStack, { .reason = SuspendReason::kOther });
			}
		}

		{
			BSSpinLockGuard suspendGuard(vmInterface->suspendQueueLock);
			dumpSuspendQueue(*vmInterface->stacksToResume, *vmInterface->stacksToResumeOverflow);
			dumpSuspendQueue(*vmInterface->stacksToSuspend, *vmInterface->stacksToSuspendOverflow);
		}

		{
			BSSpinLockGuard runningGuard(vmInterface->runningStacksLock);
			for (auto& [stackID, stack] : vmInterface->allRunningStacks) {
				if (!dumpedStacks.contains(stackID)) {
					PrintStackTrace(stack.get(), vmInterface->errorLogger);  // CALL(REL::VariantID(97753, 104491, 0x129b890).offset(), void, Stack*, ErrorLogger*)(stack.get(), errorLogger);  // PrintStackTrace
				}
			}
		}
	}

	void OpenVM::PushTask(CodeTasklet* a_tasklet)
	{
		// DIVERGENCE: The tasklet manager handles all VM tasks now
		taskletManager.PushTask(a_tasklet);
	}

	bool OpenVM::QueueFunctionCall(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query)
	{
		if (vmInterface->profilePolicy != nullptr) {
			vmInterface->profilePolicy->StackFramePushQueued(a_stack->stackID, a_stack->frames, a_query);
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		BSSpinLockGuard funcQueueGuard(vmInterface->funcQueueLock);
		FunctionMessage functionMessage{};
		functionMessage.type = FunctionMessage::Type::kCall;
		functionMessage.stack = a_stack;
		functionMessage.funcQuery = a_query;

		bool pushed = vmInterface->funcMsgQueue.Push(&functionMessage);

		if (!pushed) {
			vmInterface->overflowFuncMsgs.push_back(functionMessage);
			pushed = true;
		}

		vmInterface->uiWaitingFunctionMessages += 1;

		return pushed;
	}

	void OpenVM::QueueReturn(const BSTSmartPointer<Stack>& a_stack)
	{
		if (vmInterface->profilePolicy != nullptr) {
			const auto owningFunction = a_stack->top->owningFunction;
			vmInterface->profilePolicy->StackFramePopQueued(a_stack->stackID, a_stack->frames - 1, a_stack->top->self, owningFunction->GetObjectTypeName(), owningFunction->GetStateName(), owningFunction->GetName());
		}

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  funcQueueGuard(vmInterface->funcQueueLock);

		FunctionMessage functionMessage{};
		functionMessage.type = FunctionMessage::Type::kReturn;
		functionMessage.stack = a_stack;
		functionMessage.funcQuery = nullptr;

		bool pushed = vmInterface->funcMsgQueue.Push(&functionMessage);

		if (!pushed) {
			vmInterface->overflowFuncMsgs.push_back(functionMessage);
		}

		vmInterface->uiWaitingFunctionMessages += 1;
	}

	void OpenVM::FreezeStack(const BSTSmartPointer<Stack>& a_stack)
	{
		a_stack->freezeState = Stack::FreezeState::kFrozen;
		BSSpinLockGuard guard(vmInterface->frozenStacksLock);

		a_stack->nextStack = vmInterface->frozenStacks;
		vmInterface->frozenStacks = a_stack;

		vmInterface->frozenStacksCount++;
	}

	void OpenVM::SetWaitingForLatent(VMStackID a_stackID)
	{
		BSSpinLockGuard guard(vmInterface->runningStacksLock);

		BSTSmartPointer<Stack> stack;
		if (const auto it = vmInterface->allRunningStacks.find(a_stackID); it != vmInterface->allRunningStacks.end()) {
			stack = it->second;
		}

		if (!stack) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "Stack %d is not running but was requested to wait on a latent call - ignoring request", a_stackID);
			return;
		}

		if (stack->state != Stack::State::kRunning) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostError(vmInterface->errorLogger, stack.get(), Severity::kError, "Stack %d is waiting but was requested to wait on a latent call - ignoring request", a_stackID);
			return;
		}

		if (vmInterface->waitingLatentReturns.contains(a_stackID)) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostError(vmInterface->errorLogger, stack.get(), Severity::kError, "Stack is already waiting on a latent call (this should never happen) ignoring latent request");
			return;
		}

		stack->state = Stack::State::kWaitingOnLatentFunction;
		vmInterface->waitingLatentReturns.insert_or_assign(a_stackID, stack);

		// the object this stack locked for the call is released while it waits
		if (stack->top && stack->top->self.IsObject()) {
			if (const auto& object = stack->top->self.GetObject()) {
				object->UnlockFromStack(stack.get());
			}
		}
	}

	bool OpenVM::StartScriptExecution(const BSTSmartPointer<Stack>& a_stack)
	{
		if (a_stack->owningTasklet != nullptr) {
			a_stack->owningTasklet->resumeReason = ::Internal::CodeTasklet::ResumeReason::kFunctionCall;
		} else {
			const auto newTasklet = new CodeTasklet(a_stack.get(), vmInterface->AsVanillaVM(), vmInterface->errorLogger);
			a_stack->owningTasklet = BSTSmartPointer(reinterpret_cast<RE::BSScript::Internal::CodeTasklet*>(newTasklet));
		}

		PushTask(reinterpret_cast<CodeTasklet*>(a_stack->owningTasklet.get()));
		return true;
	}

	// TODO: Finish simplifying this spaghetti code. It works as-is currently
	OpenVM::FunctionCallStatus OpenVM::AttemptFunctionCall(BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query, bool a_callingFromTasklets)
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
		// DIVERGENCE: Skyrim crashes in its error messages when the type is null
		const auto typeName = [&] {
			return objectTypeInfo != nullptr ? objectTypeInfo->GetName() : "<unknown object>";
		};
		// ---------------- Guard checks before calling function -----------------------------

		// DIVERGENCE: Early-return when stack depth hits over 2000 frames
		// This is a more lenient version of the Recursion monitor mod, but built-in
		if (a_stack->frames >= 2000) {
			FormatAndPostError(vmInterface->errorLogger, a_stack, Severity::kError, "Stack overflow - returning None");
			return failCall();
		}

		// DIVERGENCE: Non-playroom scripts do not get to run while the VRPlayroom is loaded
		// Many mods run as-if the playroom is the actual game world/session, which causes subtle breakages
		// Those scripts stay paused while the player is in the playroom
		if (REL::Module::IsVR() && VR::IsPlayroomActive()) {
			if (!IsVRPlayroomQuestInStack(a_stack, a_query)) {
				// Non-playroom script. Keep it parked
				a_stack->state = Stack::State::kRetryCall;
				SuspendStack(a_stack, a_query, { .reason = SuspendReason::kWaitingPlayroomVR });
				return FunctionCallStatus::kStalled;
			}
		}

		// A retry decodes the call again. Member operands belong to the
		// caller, whose ownership was released while it was parked.
		if (a_stack->top && a_stack->top->self.IsObject()) {
			const auto caller = a_stack->top->self.GetObject();
			if (caller && caller->GetOwningStack() != a_stack.get() && !caller->TryLockToStack(a_stack.get())) {
				if (a_callingFromTasklets) {
					QueueFunctionCall(a_stack, a_query);
				} else {
					a_stack->state = Stack::State::kWaitingOnOtherStackForCall;
					SuspendStack(a_stack, a_query, { .reason = SuspendReason::kObjectFree, .object = caller });
				}
				return FunctionCallStatus::kStalled;
			}
		}

		// Check 1: No call information
		if (a_query == nullptr || !a_query->GetFunctionCallInfo(callType, objectTypeInfo, fnName, functionSelf, args)) {
			FormatAndPostError(vmInterface->errorLogger, a_stack, Severity::kError, "Unable to obtain function call information - returning None");
			return failCall();
		}

		// Check 2: Null object on non-static method
		const auto selfIsNull = !functionSelf.IsObject() || functionSelf.GetObject() == nullptr;
		if (callType != IFuncCallQuery::CallType::kStatic && selfIsNull) {
			FormatAndPostError(vmInterface->errorLogger, a_stack, Severity::kError, "Cannot call %s() on a None object, aborting function call", fnName.c_str());
			return failCall();
		}

		// Check 3: Call on invalid object
		if (!selfIsNull && !functionSelf.GetObject()->valid) {
			FormatAndPostError(vmInterface->errorLogger, a_stack, Severity::kError, "%s.%s() being called on an invalid object, aborting function call", typeName(), fnName.c_str());
			return failCall();
		}

		const auto topFrame = a_stack->top;

		const auto topSelfObject = topFrame != nullptr && topFrame->self.IsObject() ? topFrame->self.GetObject() : nullptr;
		const auto functionSelfObject = functionSelf.IsObject() ? functionSelf.GetObject() : nullptr;

		// DIVERGENCE: TaskletManager holds the suspended stacks that are waiting for a specific object to become claimable
		// This scope exit allows all object lock events to notify after a function call or return completes, regardless of the result
		const stl::scope_exit notifyFreeObjects{ [&]() noexcept {
			// Notify on any free locks after the function return completes for all cases
			if (suspendedStackManager.GetCurrentSuspendedStackCount() != 0 && topSelfObject != nullptr && topSelfObject->GetOwningStack() == nullptr && !topSelfObject->IsPendingReset()) {
				suspendedStackManager.OnObjectFree(topSelfObject, a_callingFromTasklets);
			}

			if (suspendedStackManager.GetCurrentSuspendedStackCount() != 0 && functionSelfObject != nullptr && functionSelfObject->GetOwningStack() == nullptr && !functionSelfObject->IsPendingReset()) {
				suspendedStackManager.OnObjectFree(functionSelfObject, a_callingFromTasklets);
			}
		} };

		// Check 4: Call on object initializing, but stack is not the initializer
		if (!selfIsNull) {
			auto selfObj = functionSelf.GetObject();

			const auto selfObjConstructed = selfObj->constructed;
			const auto isInitializeStack = a_stack->stackType == Stack::StackType::kInitialize || a_stack->stackType == Stack::StackType::kPropertyInitialize;

			if (!selfObjConstructed || (!selfObj->initialized && !isInitializeStack)) {
				// The initializer may need the caller to finish and release this wait.
				ExchangeObjectLock(a_stack.get(), topSelfObject.get(), nullptr);
				if (!a_callingFromTasklets) {
					a_stack->state = Stack::State::kWaitingOnOtherStackForCall;
					// Initializing stacks should not wait for themselves to initialize, they are miscellaneous
					auto suspendReason = isInitializeStack ? SuspendReason::kOther : SuspendReason::kObjectInit;
					SuspendStack(a_stack, a_query, { .reason = suspendReason, .object = selfObj });
					return FunctionCallStatus::kStalled;
				}

				QueueFunctionCall(a_stack, a_query);
				return FunctionCallStatus::kStalled;
			}
		}

		if (!ExchangeObjectLock(a_stack.get(), topSelfObject.get(), functionSelfObject.get())) {
			if (!a_callingFromTasklets) {
				a_stack->state = Stack::State::kWaitingOnOtherStackForCall;
				SuspendStack(a_stack, a_query, { .reason = SuspendReason::kObjectFree, .object = functionSelfObject });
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
		bool                            isAutoPropertyAccessor = false;
		switch (callType) {
		case IFuncCallQuery::CallType::kMember:
			{
				if (!GetMemberMethod(objectTypeInfo, fnName, functionSelf.GetObject()->currentState, targetTypeInfo, function)) {
					FormatAndPostError(vmInterface->errorLogger, a_stack, Severity::kError, "Method %s not found on %s. Aborting call and returning None", fnName.c_str(), typeName());
					return abortCall();
				}
				functionSelf.SetObject(functionSelf.GetObject(), targetTypeInfo->GetRawType());
				break;
			}
		case IFuncCallQuery::CallType::kStatic:
			{
				if (objectTypeInfo != nullptr) {
					objectTypeInfo->LookupDeclaredStaticFunction(fnName, function, true);
				}

				if (function == nullptr) {
					FormatAndPostError(vmInterface->errorLogger, a_stack, Severity::kError, "Static function %s not found on object %s. Aborting call and returning None", fnName.c_str(), typeName());
					return abortCall();
				}
				break;
			}
		case IFuncCallQuery::CallType::kGetter:
		case IFuncCallQuery::CallType::kSetter:
			{
				PropertyTypeInfo propertyTypeInfo{};
				if (objectTypeInfo == nullptr || !objectTypeInfo->GetPropertyInfo(fnName.c_str(), targetTypeInfo, propertyTypeInfo)) {
					FormatAndPostError(vmInterface->errorLogger, a_stack, Severity::kError, "Property %s not found on %s. Aborting call and returning None", fnName.c_str(), typeName());
					return abortCall();
				}
				functionSelf.SetObject(functionSelf.GetObject(), targetTypeInfo->GetRawType());

				if (callType == IFuncCallQuery::CallType::kGetter) {
					propertyTypeInfo.GetGetFunction(function);
				} else {
					propertyTypeInfo.GetSetFunction(function);
				}

				if (function == nullptr) {
					FormatAndPostError(vmInterface->errorLogger, a_stack, Severity::kError, "Property %s for property %s not found on %s. Aborting call and returning None",
						callType == IFuncCallQuery::CallType::kGetter ? "getter" : "setter", fnName.c_str(), typeName());

					return abortCall();
				}

				// The linker only sets a getter/setter when there is no auto var, so this is the game's AutoPropGet/SetFunction
				isAutoPropertyAccessor = propertyTypeInfo.autoVarIndex != -1;
				break;
			}
		default:
			{
				break;
			}
		}

		// DIVERGENCE: The vast majority of tasklet native functions are safe to call anytime during a game session (ex: `Math.tangent`, `Game.GetFormFromFile`), as
		// tasklet natives are expected to enforce thread-safety, not the VM.
		// However, testing showed a rare case where a mod's tasklet native broke when unbounded from tasklet workers, so all
		// natives are marked unsafe.
		// Performance: Most real-world scripts use significantly more non-tasklet natives than natives, they will see little performance loss
		// Some scripts use notable tasklet natives and will see greater performance loss. All scripts will be massively faster than vanilla in the vast
		// majority of cases
		// Auto-property accessors report native but only copy a variable of the locked object, so they stay on the tasklet like vanilla
		// DIVERGENCE: The few natives in `WorkerNatives` are known to be safe and stay on the worker
		const bool functionCallableFromTasklets = function->CanBeCalledFromTasklets() &&
		                                          (!function->GetIsNative() || isAutoPropertyAccessor || WorkerNatives::CanRunOnWorker(function.get()));

		// DIVERGENCE: Update window. While the window is open, a tasklet hands its non-tasklet native to the update thread instead of queueing it for the next Update.
		// `a_callingFromTasklets` can also be true on the update thread (`PapyrusVM.ShallowClone`), which would then wait for itself, so check for a real worker
		const bool handOverToUpdateThread = a_callingFromTasklets && !functionCallableFromTasklets && TaskletManager::IsWorkerThread() && IsUpdateWindowOpen();

		if (!a_callingFromTasklets || functionCallableFromTasklets || handOverToUpdateThread) {
			if (!ValidateSignatureAndFixupNones(function, args, vmInterface->errorLogger, a_stack)) {
				return abortCall();
			}

			switch (a_stack->PushFrame(function, objectTypeInfo, functionSelf, args)) {
			case IMemoryPagePolicy::AllocationStatus::kSuccess:
				{
					IFunction::CallResult callResult;
					if (handOverToUpdateThread) {
						if (!RunNativeOnUpdateThread(a_stack, function, callResult)) {
							// The window closed between the check and the hand-over. Retry may read a different receiver.
							a_stack->PopFrame();
							releaseTakenLock();
							QueueFunctionCall(a_stack, a_query);
							return FunctionCallStatus::kStalled;
						}
					} else {
						// DIVERGENCE: A stack woken by a lock release can get here in the same `Update` as a deferred native, so it follows the compatibility helper too
						if (!a_callingFromTasklets && compatibilityHelper.IsBlockedForUpdateWindow(function.get(), a_stack)) {
							callResult = IFunction::CallResult::kFailedRetry;
						} else {
							if (!a_callingFromTasklets) {
								compatibilityHelper.NoteFunctionCall(function.get(), a_stack);
							} else if (!isAutoPropertyAccessor) {
								// Auto-property accessors are never in the deferred list, skip the lookup on every read and write
								compatibilityHelper.NoteWorkerCall(function.get(), a_stack);
							}
							callResult = function->Call(a_stack, vmInterface->errorLogger, vmInterface->AsVanillaVM(), a_callingFromTasklets);
						}
					}

					switch (callResult) {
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
							// NOTE: Latents can return `kInProgress`, and also theoretically can invoke `ReturnFromLatent`
							// while this function call is completing on a separate thread (or even as part of `call` although that shouldn't be viable)
							// After returning here from a tasklet, the tasklet must *not* do anything other than cleanly back all the way out and stop the
							// current process slice. This is the case today, so it's not a real risk to allow Latents to run within tasklets in the Update window
							return FunctionCallStatus::kStalled;
						}
					case IFunction::CallResult::kFailedRetry:
						{
							a_stack->PopFrame();
							releaseTakenLock();
							a_stack->state = Stack::State::kRetryCall;
							SuspendStack(a_stack, a_query, { .reason = SuspendReason::kOther });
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
					FormatAndPostError(vmInterface->errorLogger, a_stack, Severity::kError, "Unable to push new stack frame to call %s.%s()", typeName(), fnName.c_str());
					return abortCall();
				}
			case IMemoryPagePolicy::AllocationStatus::kOutOfMemory:
				{
					a_stack->state = Stack::State::kWaitingOnMemory;
					releaseTakenLock();
					SuspendStack(a_stack, a_query, { .reason = SuspendReason::kOther });
					return FunctionCallStatus::kStalled;
				}
			default:
				{
					stl::report_and_fail("Unexpected allocation status result");
				}
			}
		}

		// Do not hold a separate receiver while a retry reacquires the caller.
		releaseTakenLock();
		QueueFunctionCall(a_stack, a_query);
		return FunctionCallStatus::kStalled;
	}

	bool OpenVM::AttemptFunctionReturn(const BSTSmartPointer<Stack>& a_stack, bool a_frameCompleted, bool a_callingFromTasklets, bool a_wakeWaiters)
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
					FormatAndPostError(vmInterface->errorLogger, a_stack, Severity::kError, "Unable to resume function (missing tasklet information) - returning None");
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

		const bool callerReady = stackFrameSelfObj == nullptr || stackFrameSelfObj->initialized ||
		                         a_stack->stackType == Stack::StackType::kInitialize || a_stack->stackType == Stack::StackType::kPropertyInitialize;

		// DIVERGENCE: TaskletManager holds the suspended stacks that are waiting for a specific object to become claimable
		// This scope exit allows all object lock events to notify after a function call or return completes, regardless of the result
		const stl::scope_exit notifyFreeObjects{ [&]() noexcept {
			if (!a_wakeWaiters) {
				return;  // The `Update` sweep finds the free objects
			}

			// Notify on any free locks after the function return completes for all cases
			if (suspendedStackManager.GetCurrentSuspendedStackCount() != 0 && topSelfObj != nullptr && topSelfObj->GetOwningStack() == nullptr && !topSelfObj->IsPendingReset()) {
				suspendedStackManager.OnObjectFree(topSelfObj, a_callingFromTasklets);
			}

			if (suspendedStackManager.GetCurrentSuspendedStackCount() != 0 && stackFrameSelfObj != nullptr && stackFrameSelfObj->GetOwningStack() == nullptr && !stackFrameSelfObj->IsPendingReset()) {
				suspendedStackManager.OnObjectFree(stackFrameSelfObj, a_callingFromTasklets);
			}
		} };

		if (callerReady && ExchangeObjectLock(a_stack.get(), topSelfObj.get(), stackFrameSelfObj.get())) {
			return popAndResume();
		}

		// DIVERGENCE: Queued returns always pop a frame, which would be the caller's when the call was aborted. Suspend those instead
		if (a_callingFromTasklets && a_frameCompleted) {
			QueueReturn(a_stack);
		} else {
			// Another thread can resume the stack once it is parked, do not touch it afterwards
			a_stack->state = a_frameCompleted ? Stack::State::kWaitingOnOtherStackForReturn : Stack::State::kWaitingOnOtherStackForReturnNoPop;
			SuspendStack(a_stack, nullptr, { .reason = callerReady ? SuspendReason::kObjectFree : SuspendReason::kObjectInit, .object = stackFrameSelfObj });
		}
		return false;
	}

	void OpenVM::ProcessResetQueue(float a_budgetMS)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard  guard(vmInterface->objectResetLock);

		const auto totalBudgetMicroseconds = static_cast<long long>(a_budgetMS * 1000);  // budget in microseconds

		const auto startTime = std::chrono::steady_clock::now();

		// FIFO queue, reset each object in order following the budget
		for (auto it = vmInterface->objectsAwaitingReset.begin(); it != vmInterface->objectsAwaitingReset.end();) {
			auto currentTime = std::chrono::steady_clock::now();
			auto microSecondsElapsed = std::chrono::duration_cast<std::chrono::microseconds>(currentTime - startTime).count();
			if (microSecondsElapsed > totalBudgetMicroseconds) {
				break;
			}

			auto object = *it;

			if (AttemptObjectReset(object)) {
				it = vmInterface->objectsAwaitingReset.erase(it);
			} else {
				++it;
			}
		}
	}

	void OpenVM::ProcessMessageQueue(float a_budgetMS, float a_updateBudgetMS, std::chrono::steady_clock::time_point a_updateStart, uint32_t& a_outRunningStacksCount, uint32_t& a_outFunctionMsgCount)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		const auto       totalBudgetMicroseconds = static_cast<long long>(a_budgetMS * 1000);  // budget in microseconds
		const auto       startTime = std::chrono::steady_clock::now();

		{
			BSSpinLockGuard guard(vmInterface->runningStacksLock);
			a_outRunningStacksCount = vmInterface->allRunningStacks.size();
		}

		{
			BSSpinLockGuard guard(vmInterface->funcQueueLock);
			a_outFunctionMsgCount = vmInterface->uiWaitingFunctionMessages;
		}

		long long       microSecondsElapsed = 0;
		FunctionMessage message;
		while (microSecondsElapsed < totalBudgetMicroseconds) {
			bool popped;
			{
				BSSpinLockGuard guard(vmInterface->funcQueueLock);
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
					FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "Internal Error: Unknown function message");
				}
			}

			auto currentTime = std::chrono::steady_clock::now();
			microSecondsElapsed = std::chrono::duration_cast<std::chrono::microseconds>(currentTime - startTime).count();
		}

		// DIVERGENCE: The regular queue logic is done, serve the natives the tasklets handed over for the rest of the Update budget
		ProcessUpdateWindow(a_updateBudgetMS, a_updateStart);
	}

	void OpenVM::ProcessResumeQueue(const float a_budgetMS, uint32_t& a_suspendedStacksCount)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto totalBudgetMicroseconds = static_cast<long long>(a_budgetMS * 1000);  // budget in microseconds
		auto       startTime = std::chrono::steady_clock::now();
		const auto elapsedMicroseconds = [&startTime] {
			return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - startTime).count();
		};

		// NOTE: Interestingly, frozen stacks is *not* locked here with frozenStacksLock (Update already holds it)
		auto                   currentStack = vmInterface->frozenStacks;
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
						vmInterface->frozenStacks = nextStack;  // no failed predecessor: this stack is the head
					} else {
						lastFrozenStack->nextStack = nextStack;  // stack1 -> thawed -> stack3 becomes stack1 -> stack3
					}
					currentStack->nextStack = nullptr;  // thawed stack no longer part of the chain
					currentStack = nextStack;
					vmInterface->frozenStacksCount--;
				}

				// Strict compare, like the original: exactly-on-budget still continues
				if (elapsedMicroseconds() > totalBudgetMicroseconds) {
					break;
				}
			}
		}

		SuspendedStack suspendedStack{};
		// Overstressed ignores the budget; otherwise the timer is re-read here rather than reusing the frozen walk's result
		bool continueProcessing = vmInterface->overstressed || elapsedMicroseconds() <= totalBudgetMicroseconds;

		{
			BSSpinLockGuard guard(vmInterface->suspendQueueLock);
			// DIVERGENCE: Suspended stack manager should be included in this stack count
			a_suspendedStacksCount = vmInterface->stacksToSuspendOverflow->size() + vmInterface->stacksToSuspend->size() + vmInterface->stacksToResume->size() + vmInterface->stacksToResumeOverflow->size() + suspendedStackManager.GetCurrentSuspendedStackCount();

			// DIVERGENCE: While in the playroom, non-playroom stacks intentionally park and pause. SuspendedStackCount is `0` to prevent stack dumping or other "large suspended stacks" logic,
			// as the parking is intentional
			if (REL::Module::IsVR() && VR::IsPlayroomActive()) {
				a_suspendedStacksCount = 0;
			}

			const auto currentStacksToResume = vmInterface->stacksToSuspend;
			const auto currentStacksToResumeOverFlow = vmInterface->stacksToSuspendOverflow;
			vmInterface->stacksToSuspend = vmInterface->stacksToResume;
			vmInterface->stacksToSuspendOverflow = vmInterface->stacksToResumeOverflow;
			vmInterface->stacksToResume = currentStacksToResume;
			vmInterface->stacksToResumeOverflow = currentStacksToResumeOverFlow;

			// First pop happens inside the same critical section as the swap
			if (continueProcessing) {
				continueProcessing = PopNextStackToResume(suspendedStack);
			}
		}

		while (continueProcessing) {
			AttemptStackResume(suspendedStack, false);

			// Original re-takes the lock first, then evaluates the budget/overstress check and pops inside it
			BSSpinLockGuard guard(vmInterface->suspendQueueLock);
			if (!vmInterface->overstressed || vmInterface->stacksToResume->size() == 0) {
				continueProcessing = elapsedMicroseconds() <= totalBudgetMicroseconds;
			} else {
				// Overstressed VM only counts budget from the moment of non-overstressed and/or empty `stacksToResume`; keep going
				startTime = std::chrono::steady_clock::now();
			}
			if (continueProcessing) {
				continueProcessing = PopNextStackToResume(suspendedStack);
			}
		}

		// DIVERGENCE: Suspended stacks is fractured to allow stacks suspending under an object to have more sophisticated logic to
		// unsuspend when the object is available after a typical function call or return. The original suspend queue now only exists for rare suspension from
		// foreign stack manipulation (ex: `SetWaitingOnLatent` from CLIB latent functions or original game logic), so it's expected to stay tiny
		// This VM update loop runs through the suspended stack manager. The manager's more sophisticated unsuspend logic is expected to resolve much faster than vanilla,
		// so it is not given any budget checks
		suspendedStackManager.Update(false);
	}

	// NOTE: Called by `CleanupObjects` TODO: Should be CleanupLoad
	void OpenVM::ProcessArrayCleanup(float a_budgetMS)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  guard(vmInterface->arraysLock);

		RoundRobinCleanup(a_budgetMS, vmInterface->arrays, vmInterface->nextArrayToClean, [](const BSTSmartPointer<Array>& a_array) {
			return a_array == nullptr || a_array->GetRefCount() == 1;
		});
	}

	void OpenVM::ProcessObjectCleanup(float a_budgetMS, uint32_t& a_outDetachObjectCount)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  guard(vmInterface->attachedScriptsLock);
		a_outDetachObjectCount = vmInterface->objectsAwaitingCleanup.size();

		RoundRobinCleanup(a_budgetMS, vmInterface->objectsAwaitingCleanup, vmInterface->nextObjectToClean, [this](BSTSmartPointer<Object>& a_object) {
			if (a_object == nullptr) {
				return true;
			}
			if (a_object->GetOwningStack() == nullptr) {
				BreakObjectCircularReferences(a_object, vmInterface->handlePolicy->EmptyHandle());
			}
			return a_object->handleRef.GetRefCount() <= 1;
		});
	}

	bool OpenVM::GetObjectTypeInfoNoLock(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfo) const
	{
		a_outTypeInfo = nullptr;

		if (const auto it = vmInterface->objectTypeMap.find(a_className); it != vmInterface->objectTypeMap.end()) {
			a_outTypeInfo = it->second;
		}

		if (a_outTypeInfo != nullptr && a_outTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
			return true;
		}

		a_outTypeInfo = nullptr;
		return false;
	}

	bool OpenVM::GetOrLoadObjectTypeInfoNoLock(const BSFixedString& a_className, BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_outTypeInfo)
	{
		a_outTypeInfo = nullptr;

		if (const auto it = vmInterface->objectTypeMap.find(a_className); it != vmInterface->objectTypeMap.end()) {
			a_outTypeInfo = it->second;
		}

		if (a_outTypeInfo != nullptr && (a_outTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid || a_outTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedInvalid)) {
			return true;
		}

		vmInterface->linker.allowRelinking = false;
		if (vmInterface->linker.Process(a_className)) {
			const auto it = vmInterface->objectTypeMap.find(a_className);
			if (it != vmInterface->objectTypeMap.end()) {
				a_outTypeInfo = it->second;
				if (a_outTypeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid) {
					return true;
				}
			}
		}

		a_outTypeInfo = nullptr;
		return false;
	}

	bool OpenVM::AttemptObjectReset(BSTSmartPointer<Object>& a_object)
	{
		if (a_object->GetOwningStack() != nullptr) {
			return false;
		}

		BSTScrapHashMap<BSFixedString, Variable> propertyMap{};
		std::uint32_t                            nonConvertedProperties;
		vmInterface->objectBindPolicy->GetInitialPropertyValues(a_object->handleRef.GetHandle(), a_object->type->name, propertyMap, nonConvertedProperties);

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

	bool OpenVM::AttemptStackThaw(const BSTSmartPointer<Stack>& a_frozenStack)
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

		// DIVERGENCE: Skyrim reports the stack as thawed here, which loses it. Keep it in the frozen list and retry next `Update`
		if (!stackLockClaimed) {
			return false;
		}

		// DIVERGENCE: Skyrim leaves the stack marked as frozen. Set before the push, a worker can run it right away
		a_frozenStack->freezeState = Stack::FreezeState::kUnfrozen;

		if (a_frozenStack->owningTasklet == nullptr) {
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "Unable to thaw stack (missing tasklet information)");
		} else {
			a_frozenStack->owningTasklet->resumeReason = RE::BSScript::Internal::CodeTasklet::ResumeReason::kRetryInstruction;

			PushTask(reinterpret_cast<CodeTasklet*>(a_frozenStack->owningTasklet.get()));
		}

		return true;
	}

	// DIVERGENCE: Stack suspension now goes through the suspended stack manager. All suspend stacks path are expected to provide details of suspension to allow
	// for more sophisticated unsuspending, instead of the vanilla per-frame retrying of all stacks within a budget
	void OpenVM::SuspendStack(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query, const SuspendedStackManager::SuspendDetails& a_details)
	{
		auto suspendedStack = SuspendedStack{ .stack = a_stack, .funcCallQuery = a_query };
		suspendedStackManager.SuspendStack(suspendedStack, a_details);
	}

	bool OpenVM::PopNextStackToResume(SuspendedStack& a_suspendedStack) const
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		if (vmInterface->stacksToResume->TryPop(&a_suspendedStack)) {
			return true;
		}

		if (!vmInterface->stacksToResumeOverflow->empty()) {
			// Overstressed -> Pop and return first element. Non-overstressed -> Pop and return last element
			/*
			 * Noting here, most likely reason Skyrim does this is to prevent backlog starvation, staying on the
			 * fast path at the cost of potential stack churning (last stack popped -> fails to resume -> pushed back in non-overflow)
			 * Fast time, but unfair to stacks
			 *
			 * Overstressed -> Pop first element. Fair, prevents backlog starvation but costs real time O(N) to shift the elements
			 */
			if (!vmInterface->overstressed) {
				a_suspendedStack = (*vmInterface->stacksToResumeOverflow)[vmInterface->stacksToResumeOverflow->size() - 1];
				vmInterface->stacksToResumeOverflow->pop_back();
			} else {
				a_suspendedStack = (*vmInterface->stacksToResumeOverflow)[0];
				vmInterface->stacksToResumeOverflow->erase(&(*vmInterface->stacksToResumeOverflow)[0]);
			}

			if (vmInterface->stacksToResumeOverflow->empty()) {
				vmInterface->stacksToResumeOverflow->shrink_to_fit();
			}
			return true;
		}
		return false;
	}

	void OpenVM::CreateStack(Stack::StackType a_type, BSTSmartPointer<IStackCallbackFunctor>& a_callbackFunctor, BSTSmartPointer<Stack>& a_outStack)
	{
		BSSpinLockGuard runningStacksGuard(vmInterface->runningStacksLock);

		// DIVERGENCE: stack ID 0 is never handed out. Vanilla gives ID 0 to the first stack created after a VM reset or a new game (and a
		// loaded save can also leave `nextStackID` at 0). `PapyrusVM.ShallowClone` returns 0 to the child and the child's stack ID to the
		// parent, so a child that owned ID 0 would make the parent believe it is the child.
		if (vmInterface->nextStackID == 0) {
			vmInterface->nextStackID = 1;
			while (vmInterface->allRunningStacks.contains(vmInterface->nextStackID)) {
				FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kWarning, "warning: stack id %d already used - checking next one", vmInterface->nextStackID);
				vmInterface->nextStackID++;
			}
		}

		// Assumption: `nextStackID` passed to the actual creator is valid, as this function loops to find the next free stack ID
		CreateStackImpl(vmInterface->nextStackID, a_type, a_callbackFunctor, a_outStack);
		vmInterface->nextStackID++;
		// DIVERGENCE: also skips 0 when the counter wraps around
		while (vmInterface->nextStackID == 0 || vmInterface->allRunningStacks.contains(vmInterface->nextStackID)) {
			if (vmInterface->nextStackID != 0) {
				FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kWarning, "warning: stack id %d already used - checking next one", vmInterface->nextStackID);
			}
			vmInterface->nextStackID++;
		}
	}

	void OpenVM::CreateStackImpl(VMStackID a_stackID, Stack::StackType a_type, BSTSmartPointer<IStackCallbackFunctor>& a_callbackFunctor, BSTSmartPointer<Stack>& a_outStack)
	{
		BSSpinLockGuard runningStacksLockGuard(vmInterface->runningStacksLock);
		if (vmInterface->allRunningStacks.contains(a_stackID)) {
			// Do not override an existing stack
			return;
		}

		auto stack = BSTSmartPointer(new Stack(vmInterface->memoryPagePolicy, vmInterface->profilePolicy, a_stackID, a_type, a_callbackFunctor));
		a_outStack = stack;

		vmInterface->allRunningStacks.emplace(a_stackID, stack);
	}

	void OpenVM::CleanupStack(const BSTSmartPointer<Stack>& a_stack)
	{
		if (a_stack == nullptr) {
			return;
		}

		BSSpinLockGuard runningStacksGuard(vmInterface->runningStacksLock);

		const auto it = vmInterface->allRunningStacks.find(a_stack->stackID);
		if (it == vmInterface->allRunningStacks.end()) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kWarning, "warning: stack id %d has already been cleaned up - ignoring cleanup request", a_stack->stackID);
		} else {
			vmInterface->allRunningStacks.erase(it);
		}
	}

	void OpenVM::DispatchObjectInit(const BSTSmartPointer<Object>& a_object)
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
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "error: Unable to call member function OnInit on object %s due to stack creation failure or queue full, call ignored.", objectTypeInfo->name.c_str());
			CleanupStack(stack);
		}
	}

	bool OpenVM::CreateArrayNoLock(TypeInfo a_elementType, uint32_t a_size, BSTSmartPointer<Array>& a_outArray)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		a_outArray = BSTSmartPointer(new (a_size) Array(a_elementType, a_size));
		vmInterface->arrays.push_back(a_outArray);
		return true;
	}

	bool OpenVM::AllStacksFrozen() const
	{
		BSSpinLockGuard frozenLockGuard(vmInterface->frozenStacksLock);
		BSSpinLockGuard runningStacksLockGuard(vmInterface->runningStacksLock);
		BSSpinLockGuard suspendStacksLockGuard(vmInterface->suspendQueueLock);
		BSSpinLockGuard funcQueueGuard(vmInterface->funcQueueLock);

		const auto runningStacks = vmInterface->allRunningStacks.size();

		// DIVERGENCE: Also account for suspended stack manager
		const auto suspendedStacks = vmInterface->stacksToSuspend->size() + vmInterface->stacksToSuspendOverflow->size() + vmInterface->stacksToResume->size() + vmInterface->stacksToResumeOverflow->size() + suspendedStackManager.GetCurrentSuspendedStackCount();

		return suspendedStacks + vmInterface->waitingLatentReturns.size() + vmInterface->frozenStacksCount + vmInterface->uiWaitingFunctionMessages >= runningStacks;
	}

	bool OpenVM::PopNextFunctionMessage(FunctionMessage& a_functionMessage)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		if (vmInterface->funcMsgQueue.TryPop(&a_functionMessage)) {
			vmInterface->uiWaitingFunctionMessages--;
			return true;
		}

		if (!vmInterface->overflowFuncMsgs.empty()) {
			vmInterface->uiWaitingFunctionMessages--;
			a_functionMessage = vmInterface->overflowFuncMsgs[vmInterface->overflowFuncMsgs.size() - 1];
			vmInterface->overflowFuncMsgs.pop_back();

			if (vmInterface->overflowFuncMsgs.empty()) {
				vmInterface->overflowFuncMsgs.shrink_to_fit();
			}
			return true;
		}
		return false;
	}

	bool OpenVM::FindBoundObjectNoLock(VMHandle a_handle, const char* a_className, BSTSmartPointer<Object>& a_result, bool requireExactMatch) const
	{
		a_result = nullptr;
		auto it = vmInterface->attachedScripts.find(a_handle);
		if (it == vmInterface->attachedScripts.end()) {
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
	bool OpenVM::DispatchPropertyCall(bool a_isGetter, BSTSmartPointer<Object>& a_obj, const BSFixedString& a_propertyName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_callback)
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
			FormatAndPostErrorNoStack(vmInterface->errorLogger, Severity::kError, "error: Unable to call %s on property %s on object %s due to stack creation failure or queue full, call ignored.",
				a_isGetter ? "getter" : "setter", a_propertyName.c_str(), type->name.c_str());
			CleanupStack(stack);
			return false;
		}
		return true;
	}

	bool OpenVM::GetMemberMethod(const BSTSmartPointer<ObjectTypeInfo>& a_objectType, const BSFixedString& a_fnName, const BSFixedString& a_stateName, BSTSmartPointer<ObjectTypeInfo>& a_outType, BSTSmartPointer<IFunction>& a_outFunc)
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

	// DIVERGENCE: Helper method to consolidate stack resume logic across multiple callers
	void OpenVM::AttemptStackResume(SuspendedStack& a_suspendedStack, bool a_callingFromTasklets)
	{
		const auto heldStack = a_suspendedStack.stack;  // original keeps a reference across the dispatch and the next pop

		// In tasklet mode, a woken stack has no running tasklet to carry on once its call or return completes (the tasklet that
		// parked it already exited). This hands the completed call back to the stack's own tasklet (kFunctionReturn + PushTask), the
		// same push the non-tasklet branch of `AttemptFunctionReturn` does itself. Outside tasklet mode that push has already happened
		const auto resumeTaskletAfterReturn = [&] {
			const auto owningTasklet = BSTSmartPointer(reinterpret_cast<CodeTasklet*>(a_suspendedStack.stack->owningTasklet.get()));
			if (owningTasklet == nullptr) {
				FormatAndPostError(vmInterface->errorLogger, a_suspendedStack.stack, Severity::kError, "Unable to resume function (missing tasklet information) - returning None");
				a_suspendedStack.stack->returnValue = Variable();
				QueueReturn(a_suspendedStack.stack);
				return;
			}

			owningTasklet->resumeReason = CodeTasklet::ResumeReason::kFunctionReturn;
			PushTask(owningTasklet.get());
		};

		// TODO: Unsure why the stack is looked up by its own ID, appears to validate its in the runningStacks? Unsure why that is needed
		BSTSmartPointer<Stack> stack = nullptr;
		if (GetStackByID(heldStack->stackID, stack)) {
			switch (heldStack->state.get()) {
			case Stack::State::kWaitingOnMemory:
			case Stack::State::kWaitingOnOtherStackForCall:
			case Stack::State::kRetryCall:
				{
					a_suspendedStack.stack->state = Stack::State::kRunning;
					switch (AttemptFunctionCall(a_suspendedStack.stack, a_suspendedStack.funcCallQuery, a_callingFromTasklets)) {
					case FunctionCallStatus::kRunning:
						// A script function was set up on a new frame. Only reported in tasklet mode, where the call leaves it to the caller
						// to continue into the new frame. No tasklet is running for this stack, so start one (kFunctionCall + PushTask)
						if (a_callingFromTasklets) {
							StartScriptExecution(a_suspendedStack.stack);
						}
						break;
					case FunctionCallStatus::kComplete:
						// The call and its return finished synchronously. Only reported in tasklet mode, hand the result back to the stack's tasklet
						if (a_callingFromTasklets) {
							resumeTaskletAfterReturn();
						}
						break;
					case FunctionCallStatus::kStalled:
						// Re-suspended, queued, handed to a native in progress, or already pushed to its tasklet. Nothing left to do here
						break;
					}
					break;
				}
			case Stack::State::kWaitingOnOtherStackForReturn:
				{
					a_suspendedStack.stack->state = Stack::State::kRunning;
					// Outside tasklet mode a successful return pushes the stack's tasklet itself and reports false. In tasklet mode it reports
					// true and leaves the continuation to the caller, so the stack has to be handed back to its tasklet here
					if (AttemptFunctionReturn(stack, true, a_callingFromTasklets) && a_callingFromTasklets) {
						resumeTaskletAfterReturn();
					}
					break;
				}
			case Stack::State::kWaitingOnOtherStackForReturnNoPop:
			case Stack::State::kRetryReturnNoPop:
				{
					a_suspendedStack.stack->state = Stack::State::kRunning;
					// Same as the return above, but for an aborted call: its frame was never pushed or was already popped, so the return pops nothing
					if (AttemptFunctionReturn(stack, false, a_callingFromTasklets) && a_callingFromTasklets) {
						resumeTaskletAfterReturn();
					}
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
	}

	// DIVERGENCE: Helper method to migrate data as-needed for a vanilla save
	void OpenVM::PrepareForSave()
	{
		{
			BSSpinLockGuard guard(vmInterface->suspendQueueLock);
			auto            allSuspendedStacks = suspendedStackManager.ExtractAllSuspendedStacks();
			for (auto& suspendedStack : allSuspendedStacks) {
				const bool pushed = vmInterface->stacksToSuspend->Push(&suspendedStack);
				if (!pushed) {
					vmInterface->stacksToSuspendOverflow->push_back(suspendedStack);
				}
			}
			// After save, vanilla Update loop will poll and retry all suspended stacks, naturally migrating them back to the suspendedStackManager over
			// the next few update loops
		}
	}

	void OpenVM::OpenUpdateWindow()
	{
		// Re-entrancy was shown to be possible in https://github.com/Nightfallstorm/OpenPapyrus/issues/26
		// If the window was already left open by a different call, we will leave it open to avoid
		// dropping real waiting requests
		auto expected = UpdateWindow::Closed();
		updateRequests.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
	}

	// Tasklet worker side. The callee frame is already pushed. Returns false (nothing pushed) when the window is closed
	bool OpenVM::RunNativeOnUpdateThread(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFunction>& a_function, IFunction::CallResult& a_resultOut)
	{
		UpdateWindow::Request request{ .stack = a_stack, .function = a_function.get() };

		auto head = updateRequests.load(std::memory_order_relaxed);
		do {
			if (head == UpdateWindow::Closed()) {
				return false;
			}
			request.next = head;
		} while (!updateRequests.compare_exchange_weak(head, &request, std::memory_order_acq_rel, std::memory_order_relaxed));

		// While the update thread is serving it picks a request up in well under a microsecond, so spin first
		bool done = false;
		for (std::uint32_t i = 0; i < UpdateWindow::kWorkerSpinPauses; ++i) {
			if (request.state.load(std::memory_order_acquire) == UpdateWindow::Request::kDone) {
				done = true;
				break;
			}
			_mm_pause();
		}

		if (!done) {
			std::uint32_t expected = UpdateWindow::Request::kPending;
			if (request.state.compare_exchange_strong(expected, UpdateWindow::Request::kSleeping, std::memory_order_acq_rel)) {
				while (request.state.load(std::memory_order_acquire) == UpdateWindow::Request::kSleeping) {
					request.state.wait(UpdateWindow::Request::kSleeping, std::memory_order_acquire);
				}
			}
		}

		a_resultOut = request.result;
		return true;
	}

	// Update thread side. Runs a list taken from the queue, returns how many calls it ran
	std::uint32_t OpenVM::ServeUpdateRequests(UpdateWindow::Request* a_list)
	{
		// The queue is LIFO (pushes prepend), reverse to serve in arrival order
		UpdateWindow::Request* ordered = nullptr;
		while (a_list != nullptr) {
			const auto next = a_list->next;
			a_list->next = ordered;
			ordered = a_list;
			a_list = next;
		}

		std::uint32_t served = 0;
		while (ordered != nullptr) {
			const auto request = ordered;
			ordered = request->next;  // Read before the worker is released, `request` is gone once it sees kDone

			// Same as the message queue path: the call runs in update mode (`a_callingFromTasklets` false). The worker handles whatever comes back
			if (compatibilityHelper.IsBlockedForUpdateWindow(request->function, request->stack)) {
				request->result = IFunction::CallResult::kFailedRetry;
			} else {
				compatibilityHelper.NoteFunctionCall(request->function, request->stack);
				request->result = request->function->Call(request->stack, vmInterface->errorLogger, vmInterface->AsVanillaVM(), false);
			}

			// The exchange is the last access to `request` except the wake-up
			if (request->state.exchange(UpdateWindow::Request::kDone, std::memory_order_acq_rel) == UpdateWindow::Request::kSleeping) {
				request->state.notify_one();
			}
			++served;
		}
		return served;
	}

	// Closes the window and fails every request that was pushed but not served with kFailedRetry, instead of serving them: the budget is already spent, and the worker
	// handles the result like any native that asks to be retried (pops its frame and parks the stack, the next Update's resume phase runs the call on the update path).
	// There is at most one request per worker, so this is bounded by the worker count. Every later push sees Closed() and is refused, so no worker is left parked
	void OpenVM::CloseUpdateWindow()
	{
		auto request = updateRequests.exchange(UpdateWindow::Closed(), std::memory_order_acq_rel);
		if (request == UpdateWindow::Closed()) {
			return;  // already closed by a re-entrant Update, nothing pending
		}

		while (request != nullptr) {
			const auto next = request->next;  // Read before the worker is released, `request` is gone once it sees kDone

			request->result = IFunction::CallResult::kFailedRetry;

			// The exchange is the last access to `request` except the wake-up
			if (request->state.exchange(UpdateWindow::Request::kDone, std::memory_order_acq_rel) == UpdateWindow::Request::kSleeping) {
				request->state.notify_one();
			}
			request = next;
		}
	}

	void OpenVM::ProcessUpdateWindow(float a_updateBudgetMS, std::chrono::steady_clock::time_point a_updateStart)
	{
		using Clock = std::chrono::steady_clock;

		const auto windowStart = Clock::now();

		// The window may use `kRemainingBudgetFraction` of what is left of the Update budget (measured from the start of Update)
		const double remainingMicroseconds = static_cast<double>(a_updateBudgetMS) * 1000.0 - std::chrono::duration<double, std::micro>(windowStart - a_updateStart).count();
		const auto   deadline = windowStart + std::chrono::microseconds(static_cast<std::int64_t>((std::max)(0.0, remainingMicroseconds) * UpdateWindow::kRemainingBudgetFraction));

		auto          lastServed = windowStart;
		std::uint32_t pauses = UpdateWindow::kMinPauses;

		while (Clock::now() < deadline) {
			const auto head = updateRequests.load(std::memory_order_acquire);
			if (head == UpdateWindow::Closed()) {
				break;  // window was closed underneath this Update, likely re-entrant
			}
			// The window is open, so anything but nullptr/closed is a list of requests. Look before taking, an exchange on the shared line would slow the pushes
			if (head != nullptr) {
				ServeUpdateRequests(updateRequests.exchange(nullptr, std::memory_order_acq_rel));
				lastServed = Clock::now();
				pauses = UpdateWindow::kMinPauses;
				continue;
			}

			if (std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - lastServed).count() >= UpdateWindow::kMaxIdleMicroseconds) {
				break;
			}

			// Back off while waiting for the next call. A worker only needs microseconds to push it
			for (std::uint32_t i = 0; i < pauses; ++i) {
				if (updateRequests.load(std::memory_order_relaxed) != nullptr) {
					break;
				}
				_mm_pause();
			}
			if (pauses < UpdateWindow::kMaxPauses) {
				pauses *= 2;
			} else {
				std::this_thread::yield();
			}
		}

		CloseUpdateWindow();
	}

	void OpenVM::PrepareSaveTables()
	{
		vmInterface->scriptCount = 0;
		vmInterface->arrayCount = 0;
		auto& stringTable = Storage::As<Storage::BSScript::WritableStringTable>(vmInterface->writableStringTable);
		auto& typeTable = Storage::As<Storage::BSScript::WritableTypeTable>(vmInterface->writeableTypeTable);

		stringTable.Clear();
		typeTable.Clear();

		stringTable.RegisterString(BSFixedString(""));

		{
			BSSpinLockGuard guard(vmInterface->typeInfoLock);
			typeTable.GetOrCreate()->reserve(vmInterface->objectTypeMap.size());
		}

		const auto registerObject = [&](Object* a_object) {
			Storage::As<Storage::BSScript::Object>(*a_object).RegisterStrings(vmInterface->writableStringTable, vmInterface->writeableTypeTable);
		};

		const auto registerFuncQuery = [&](const BSTSmartPointer<IFuncCallQuery>& a_query) {
			if (a_query) {
				Storage::As<Storage::BSScript::Internal::IFuncCallQuery>(*a_query).RegisterStrings(vmInterface->writableStringTable);
			}
		};

		// Guards release in reverse: running stacks, then attached scripts
		{
			BSSpinLockGuard attachedGuard(vmInterface->attachedScriptsLock);
			BSSpinLockGuard runningGuard(vmInterface->runningStacksLock);

			// One count per attached script element, null ones included
			std::uint32_t attachedScriptCount = 0;
			for (auto& entry : vmInterface->attachedScripts) {
				for (auto& script : entry.second) {
					++attachedScriptCount;
					if (auto* object = script.get()) {  // get() strips the DiskLoaded flag
						registerObject(object);
					}
				}
			}

			for (auto& object : vmInterface->objectsAwaitingCleanup) {
				if (object) {
					registerObject(object.get());
				}
			}

			for (auto& [stackID, stack] : vmInterface->allRunningStacks) {
				if (stack) {
					Storage::As<Storage::BSScript::Stack>(*stack).RegisterStrings(vmInterface->writableStringTable, vmInterface->errorLogger);
				}
			}

			vmInterface->scriptCount = attachedScriptCount;
		}

		{
			BSSpinLockGuard arraysGuard(vmInterface->arraysLock);
			ProcessArrayCleanup(0.0f);  // Budget 0 is a full lap

			std::uint32_t count = 0;  // Null slots are counted
			for (auto& array : vmInterface->arrays) {
				++count;
				if (array) {
					Storage::As<Storage::BSScript::Array>(*array).RegisterStrings(vmInterface->writableStringTable);
				}
			}
			vmInterface->arrayCount = count;
		}

		{
			BSSpinLockGuard funcGuard(vmInterface->funcQueueLock);

			// Every queued message, no type filter. The queue's own lock is held for the list and released before the overflow array, like the original
			for (auto& message : vmInterface->funcMsgQueue.Locked()) {
				registerFuncQuery(message.funcQuery);
			}
			for (auto& message : vmInterface->overflowFuncMsgs) {
				registerFuncQuery(message.funcQuery);
			}
		}

		{
			BSSpinLockGuard suspendGuard(vmInterface->suspendQueueLock);

			// Suspend queue first, then resume
			for (auto& suspended : vmInterface->stacksToSuspend->Locked()) {
				registerFuncQuery(suspended.funcCallQuery);
			}
			for (auto& suspended : *vmInterface->stacksToSuspendOverflow) {
				registerFuncQuery(suspended.funcCallQuery);
			}
			for (auto& suspended : vmInterface->stacksToResume->Locked()) {
				registerFuncQuery(suspended.funcCallQuery);
			}
			for (auto& suspended : *vmInterface->stacksToResumeOverflow) {
				registerFuncQuery(suspended.funcCallQuery);
			}
		}
	}

	// ------------------------------- Save: section 3 -------------------------------
	namespace
	{
		Storage::SaveContext MakeSaveContext(VMInterface& a_vmInterface, SaveStorageWrapper* a_wrapper)
		{
			return { a_wrapper, &a_vmInterface.writableStringTable, static_cast<IVMSaveLoadInterface*>(&a_vmInterface), a_vmInterface.errorLogger, a_vmInterface.handlePolicy };
		}
	}

	// See `Storage` for the items
	bool OpenVM::WriteObjectTable(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle)
	{
		const auto fail = [this] {
			FormatAndPostMessage("Unable to write object table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(vmInterface->scriptCount) != BSStorageDefs::ErrorCode::kSuccess) {
			return fail();
		}

		const auto context = MakeSaveContext(*vmInterface, a_wrapper);

		// The scripts of every handle, a handle's entry stops at its first failure
		bool ok = true;
		for (auto& [handle, scripts] : vmInterface->attachedScripts) {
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
		if (a_wrapper->WriteValue<std::uint32_t>(vmInterface->objectsAwaitingCleanup.size()) != BSStorageDefs::ErrorCode::kSuccess) {
			return fail();
		}
		for (auto& object : vmInterface->objectsAwaitingCleanup) {
			if (!Storage::BSScript::Object::WriteDetached(context, object.get())) {
				return fail();
			}
		}
		return true;
	}

	bool OpenVM::WriteArrayTable(SaveStorageWrapper* a_wrapper)
	{
		const auto fail = [this] {
			FormatAndPostMessage("Unable to write array table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(vmInterface->arrayCount) != BSStorageDefs::ErrorCode::kSuccess) {
			return fail();
		}

		const auto context = MakeSaveContext(*vmInterface, a_wrapper);
		for (auto& array : vmInterface->arrays) {
			if (!Storage::BSScript::Array::WriteInfo(context, array.get())) {
				return fail();
			}
		}
		return true;
	}

	bool OpenVM::WriteStackTable(SaveStorageWrapper* a_wrapper)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const auto fail = [this] {
			FormatAndPostMessage("Unable to write stack table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(vmInterface->nextStackID) != ErrorCode::kSuccess ||
			a_wrapper->WriteValue<std::uint32_t>(vmInterface->allRunningStacks.size()) != ErrorCode::kSuccess) {
			return fail();
		}

		const auto context = MakeSaveContext(*vmInterface, a_wrapper);
		for (const auto& [stackID, stack] : vmInterface->allRunningStacks) {
			if (!Storage::BSScript::Stack::WriteTableEntry(context, stackID, IsWaitingOnLatent(stackID))) {
				return fail();  // The entry posted its own message first, like the original
			}
		}
		return true;
	}

	bool OpenVM::WriteObjects(SaveStorageWrapper* a_wrapper)
	{
		const auto fail = [this] {
			FormatAndPostMessage("Unable to write objects to save game", Severity::kError);
			return false;
		};

		const auto context = MakeSaveContext(*vmInterface, a_wrapper);

		// Every attached script, a handle's entry stops at its first failure
		bool ok = true;
		for (auto& [handle, scripts] : vmInterface->attachedScripts) {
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
		const auto emptyHandle = vmInterface->handlePolicy->EmptyHandle();
		for (auto& object : vmInterface->objectsAwaitingCleanup) {
			if (!Storage::BSScript::Object::Write(context, emptyHandle, object.get())) {
				return fail();
			}
		}
		return true;
	}

	bool OpenVM::WriteArrays(SaveStorageWrapper* a_wrapper)
	{
		const auto context = MakeSaveContext(*vmInterface, a_wrapper);
		for (auto& array : vmInterface->arrays) {
			if (!Storage::BSScript::Array::Write(context, array.get())) {
				FormatAndPostMessage("Unable to write arrays to save game", Severity::kError);
				return false;
			}
		}
		return true;
	}

	bool OpenVM::WriteStacks(SaveStorageWrapper* a_wrapper)
	{
		const auto context = MakeSaveContext(*vmInterface, a_wrapper);
		for (auto& [stackID, stack] : vmInterface->allRunningStacks) {
			if (!Storage::BSScript::Stack::Write(context, stackID, stack.get(), vmInterface->stackCallbackSaveInterface)) {
				FormatAndPostMessage("Unable to write stacks to save game", Severity::kError);
				return false;
			}
		}
		return true;
	}

	// ------------------------------- Save: sections 4 and 5 -------------------------------
	// See `Storage` for the items
	bool OpenVM::WriteFunctionMessages(SaveStorageWrapper* a_wrapper)
	{
		if (a_wrapper->WriteValue(vmInterface->uiWaitingFunctionMessages) != BSStorageDefs::ErrorCode::kSuccess) {
			return false;  // No message, like the original
		}

		const auto context = MakeSaveContext(*vmInterface, a_wrapper);

		// The queued messages (the queue's own lock is held for the list and released before the overflow array), stopping at the first failure
		bool ok = true;
		for (auto& message : vmInterface->funcMsgQueue.Locked()) {
			ok = Storage::As<Storage::BSScript::Internal::FunctionMessage>(message).Write(context);
			if (!ok) {
				break;
			}
		}
		for (auto& message : vmInterface->overflowFuncMsgs) {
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

	bool OpenVM::WriteSuspendedStacks(SaveStorageWrapper* a_wrapper)
	{
		const auto context = MakeSaveContext(*vmInterface, a_wrapper);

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
		const bool ok = writeList(*vmInterface->stacksToSuspend, *vmInterface->stacksToSuspendOverflow) &&
		                writeList(*vmInterface->stacksToResume, *vmInterface->stacksToResumeOverflow);
		if (!ok) {
			FormatAndPostMessage("Failed to write suspended stack to save game", Severity::kError);
		}
		return ok;
	}

	// ------------------------------- Save: section 8 -------------------------------
	// See `Storage` for the items
	bool OpenVM::WriteQueuedUnbinds(SaveStorageWrapper* a_wrapper)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const auto context = MakeSaveContext(*vmInterface, a_wrapper);

		bool ok = a_wrapper->WriteValue<std::uint32_t>(vmInterface->queuedUnbinds.size()) == ErrorCode::kSuccess;
		for (auto& unbind : vmInterface->queuedUnbinds) {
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
	namespace
	{
		Storage::LoadContext MakeLoadContext(OpenVM& a_vm, VMInterface& a_vmInterface, LoadStorageWrapper* a_wrapper)
		{
			return { a_wrapper, &a_vmInterface.readableStringTable, &a_vmInterface.readableTypeTable, &a_vm, reinterpret_cast<RE::BSScript::IVirtualMachine*>(&a_vmInterface),
				a_vmInterface.errorLogger, a_vmInterface.handlePolicy };
		}
	}

	// Takes the stack out of the running stacks: unlocks the objects its frames hold, pops the frames and forgets the stack. For a stack that must not run
	void OpenVM::DiscardRunningStack(const BSTSmartPointer<Stack>& a_stack)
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
		vmInterface->allRunningStacks.erase(a_stack->stackID);
	}

	// Makes the object of a detached object record: not bound to anything, queued for cleanup like every detached object
	bool OpenVM::CreateDetachedObject(const BSFixedString& a_className, BSTSmartPointer<Object>& a_objPtr)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);

		a_objPtr = nullptr;

		BSTSmartPointer<ObjectTypeInfo> type = nullptr;
		if (!GetScriptObjectType1(a_className, type)) {
			return false;
		}

		a_objPtr = Object::Create(type, vmInterface->handlePolicy, 0);
		vmInterface->objectsAwaitingCleanup.push_back(a_objPtr);
		a_objPtr->Initialize();
		return true;
	}

	// The attached objects, then the detached ones, then the function messages queued while they were made
	bool OpenVM::ReadObjectTable(LoadStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, std::uint32_t* a_objectCount, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		using CallType = IFuncCallQuery::CallType;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);

		const auto context = MakeLoadContext(*this, *vmInterface, a_wrapper);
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
			BSSpinLockGuard objectGuard(vmInterface->objectLock);
			if (vmInterface->objectTable.empty()) {
				vmInterface->objectTable.reserve(*a_objectCount);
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
				const VMHandle movedFrom = vmInterface->handlePolicy->GetHandleScriptsMovedFrom(entry.gameHandle);
				if (movedFrom != vmInterface->handlePolicy->EmptyHandle() && FindBoundObjectNoLock(movedFrom, entry.className.c_str(), object, true)) {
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

			BSSpinLockGuard objectGuard(vmInterface->objectLock);
			const auto      it = vmInterface->objectTable.find(entry.id);
			if (it != vmInterface->objectTable.end() && it->second != nullptr) {
				post(Severity::kError, "Duplicate object handle 0x%X loaded from object handle table - second object ignored", static_cast<std::uint32_t>(entry.id));
				*a_loadOk = false;
			} else {
				vmInterface->objectTable.insert_or_assign(entry.id, object);  // Also replaces a stored null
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

				BSSpinLockGuard objectGuard(vmInterface->objectLock);
				const auto      it = vmInterface->objectTable.find(id);
				if (it == vmInterface->objectTable.end() || it->second == nullptr) {
					vmInterface->objectTable.insert_or_assign(id, object);
					continue;
				}

				// The ID was registered already: when that object is attached to a game object it is taken out of the attached scripts
				const BSTSmartPointer<Object> existing = it->second;
				bool                          forciblyDetached = false;
				if (existing->GetHandle() != vmInterface->handlePolicy->EmptyHandle()) {
					const VMHandle attachedHandle = existing->GetHandle();
					if (const auto scriptsIt = vmInterface->attachedScripts.find(attachedHandle); scriptsIt != vmInterface->attachedScripts.end()) {
						auto& scripts = scriptsIt->second;
						for (auto& script : scripts) {
							if (script.get() == existing.get()) {
								scripts.erase(&script);
								if (scripts.empty()) {
									vmInterface->attachedScripts.erase(attachedHandle);
								}
								forciblyDetached = true;  // The original has no handle reset and no cleanup push here
								break;
							}
						}
					}
				}

				if (forciblyDetached) {
					vmInterface->objectTable.insert_or_assign(id, object);  // The new detached object replaces the old attached one
					post(Severity::kWarning, "Object handle 0x%X is in the detached array but is already attached to a C object. Object has been forcibly detached.", static_cast<std::uint32_t>(id));
				} else {
					post(Severity::kError, "Duplicate object handle 0x%X loaded from object handle table (detached section) - second object ignored", static_cast<std::uint32_t>(id));
					*a_loadOk = false;
				}
			}
		}

		// Phase C (always runs): making and binding objects queued function messages. Messages for objects that already existed are dropped (their saved state replaces them),
		// the rest are kept and queued again
		BSSpinLockGuard funcQueueGuard(vmInterface->funcQueueLock);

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
	bool OpenVM::ReadArrayTable(LoadStorageWrapper* a_wrapper, std::uint32_t* a_arrayCount, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);

		const auto context = MakeLoadContext(*this, *vmInterface, a_wrapper);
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

			BSSpinLockGuard objectGuard(vmInterface->objectLock);
			const auto      it = vmInterface->arrayTable.find(entry.id);
			if (it != vmInterface->arrayTable.end() && it->second != nullptr) {
				post("Duplicate array handle 0x%X loaded from object handle table - second object ignored", static_cast<std::uint32_t>(entry.id));
				*a_loadOk = false;
			} else {
				vmInterface->arrayTable.insert_or_assign(entry.id, array);
			}
		}

		return ok;
	}

	// The stack table: the stacks are made empty (`ReadStacks` fills them) and the stacks that were running before the load are put back
	bool OpenVM::ReadStackTable(LoadStorageWrapper* a_wrapper, std::uint32_t* a_stackCount, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const auto context = MakeLoadContext(*this, *vmInterface, a_wrapper);

		// The stacks running before the load: copied, then the running table is emptied
		BSTHashMap<VMStackID, BSTSmartPointer<Stack>> existingStacks;
		existingStacks.reserve(vmInterface->allRunningStacks.size());
		for (const auto& [id, existingStack] : vmInterface->allRunningStacks) {
			existingStacks.emplace(id, existingStack);
		}
		vmInterface->allRunningStacks.clear();

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		// `nextStackID` is replaced even when the count read after it fails
		bool ok = a_wrapper->ReadValue(vmInterface->nextStackID) == ErrorCode::kSuccess &&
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
				vmInterface->waitingLatentReturns.insert_or_assign(stack->stackID, stack);
			}
		}

		// The stacks that were running: kept under their ID, or renumbered when a loaded stack took it
		for (const auto& [existingID, existingStack] : existingStacks) {
			const BSTSmartPointer<Stack> oldStack = existingStack;

			const auto it = vmInterface->allRunningStacks.find(existingID);
			if (it == vmInterface->allRunningStacks.end() || it->second == nullptr) {
				vmInterface->allRunningStacks.insert_or_assign(existingID, oldStack);
				continue;
			}

			oldStack->stackID = vmInterface->nextStackID;
			vmInterface->allRunningStacks.insert_or_assign(vmInterface->nextStackID, oldStack);

			for (;;) {
				++vmInterface->nextStackID;
				const auto used = vmInterface->allRunningStacks.find(vmInterface->nextStackID);
				if (used == vmInterface->allRunningStacks.end() || used->second == nullptr) {
					break;
				}

				char message[0x400];
				std::snprintf(message, sizeof(message), "warning: stack id %d already used - checking next one", static_cast<int>(vmInterface->nextStackID));
				vmInterface->errorLogger->PostErrorImpl(message, Severity::kWarning);
			}
		}

		return ok;
	}

	// The object data of section 3: every object in the table, in the order the object table listed them
	bool OpenVM::ReadObjects(LoadStorageWrapper* a_wrapper, std::uint32_t a_objectCount, bool* a_loadOk, std::unordered_set<VMStackID>& a_pendingResetOwners)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  objectGuard(vmInterface->objectLock);  // Held for the whole loop

		const auto context = MakeLoadContext(*this, *vmInterface, a_wrapper);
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
			if (const auto it = vmInterface->objectTable.find(handle); it != vmInterface->objectTable.end()) {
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
	bool OpenVM::ReadArrays(LoadStorageWrapper* a_wrapper, std::uint32_t a_arrayCount, bool* a_loadOk)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard  objectGuard(vmInterface->objectLock);  // Held for the whole loop

		const auto context = MakeLoadContext(*this, *vmInterface, a_wrapper);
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
			if (const auto it = vmInterface->arrayTable.find(id); it != vmInterface->arrayTable.end()) {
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
	bool OpenVM::ReadStacks(LoadStorageWrapper* a_wrapper, std::uint32_t a_stackCount, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto context = MakeLoadContext(*this, *vmInterface, a_wrapper);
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
			if (const auto it = vmInterface->allRunningStacks.find(stackID); it != vmInterface->allRunningStacks.end()) {
				stack = it->second;
			}
			if (!stack) {
				post("Stack %u not found on load", static_cast<std::uint32_t>(stackID));  // The body is not skipped: the stream goes out of step, as in the original
				allOk = false;
				continue;
			}

			bool stackOk = true;
			ok = Storage::As<Storage::BSScript::Stack>(*stack).ReadBody(context, vmInterface->stackCallbackSaveInterface, &stackOk);
			if (!ok || !stackOk) {
				post("Unable to load stack %u from save game", static_cast<std::uint32_t>(stackID));
				allOk = false;
				failedStackIDs.push_back(stackID);
			}
		}

		if (a_stackCount != 0 && !(ok && allOk)) {
			// Stacks that were loaded half way, or that never got a tasklet, must not run: collected first, then discarded
			std::vector<BSTSmartPointer<Stack>> discard;
			for (auto& [id, stack] : vmInterface->allRunningStacks) {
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
	bool OpenVM::ReadFunctionMessages(LoadStorageWrapper* a_wrapper, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto context = MakeLoadContext(*this, *vmInterface, a_wrapper);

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
				if (!vmInterface->funcMsgQueue.Push(&message)) {
					vmInterface->overflowFuncMsgs.push_back(message);
				}
				vmInterface->uiWaitingFunctionMessages += 1;  // Only when it was read
			}
		}
		return ok;
	}

	// One list of section 5: the stacks waiting to be suspended or resumed
	bool OpenVM::ReadSuspendedStacks(LoadStorageWrapper* a_wrapper, BSTCommonStaticMessageQueue<SuspendedStack, 128>* a_queue, BSTArray<SuspendedStack>* a_overflow, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto context = MakeLoadContext(*this, *vmInterface, a_wrapper);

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
			BSSpinLockGuard runningStacksGuard(vmInterface->runningStacksLock);
			for (const auto stackID : failedStackIDs) {
				const auto it = vmInterface->allRunningStacks.find(stackID);
				if (it == vmInterface->allRunningStacks.end()) {
					continue;
				}
				const BSTSmartPointer<Stack> stack = it->second;  // A reference outlives the erase
				DiscardRunningStack(stack);
			}
		}
		return ok;
	}

	// The queued unbinds: the object and the number of references to release for each
	bool OpenVM::ReadQueuedUnbinds(LoadStorageWrapper* a_wrapper, bool* a_loadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk18);

		const auto context = MakeLoadContext(*this, *vmInterface, a_wrapper);

		std::uint32_t count = 0;
		bool          ok = a_wrapper->ReadValue(count) == ErrorCode::kSuccess;

		for (std::uint32_t i = 0; i < count && ok; ++i) {
			VMHandle      id = 0;
			std::uint32_t refCount = 0;
			ok = Storage::BSScript::Object::ReadQueuedUnbind(context, id, refCount);

			BSTSmartPointer<Object> object;
			*a_loadOk = GetSavedObject(id, object) && *a_loadOk;  // Also after a failed read, as in the original

			if (ok && object) {
				vmInterface->queuedUnbinds.push_back({ .obj = object, .refCount = refCount });
			}
		}

		if (!ok) {
			FormatAndPostMessage("Failed to read queued unbind array from save game", Severity::kError);
		}
		return ok;
	}

	// The end of the load for saves that were made while an object owned by a stack was waiting to be reset: those stacks are taken out of the suspended stacks the load
	// read and suspended again one by one, so they wait for the reset
	void OpenVM::SuspendPendingResetOwners(const std::unordered_set<VMStackID>& a_owners)
	{
		BSSpinLockGuard guard(vmInterface->suspendQueueLock);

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
		takeOwned(*vmInterface->stacksToSuspendOverflow);
		takeOwned(*vmInterface->stacksToResumeOverflow);

		// Moves up to half as many entries, and one more, out of each queue into its overflow array (resume queue first, then the suspend queue)
		const std::uint32_t drainCount = static_cast<std::uint32_t>(ownedStacks.size() >> 1) + 1;
		bool                suspendDrained = false;
		bool                resumeDrained = false;
		for (std::uint32_t drained = 0; (!suspendDrained || !resumeDrained) && drained < drainCount; ++drained) {
			SuspendedStack entry{};

			if (!resumeDrained) {
				if (vmInterface->stacksToResume->Pop(&entry)) {
					vmInterface->stacksToResumeOverflow->push_back(entry);
				} else {
					resumeDrained = true;
				}
			}

			if (!suspendDrained) {
				if (vmInterface->stacksToSuspend->Pop(&entry)) {
					vmInterface->stacksToSuspendOverflow->push_back(entry);
				} else {
					suspendDrained = true;
				}
			}
		}

		// Suspend them again. The two queues swap roles after each one, like `ProcessResumeQueue` does
		for (const auto& owned : ownedStacks) {
			SuspendStack(owned.stack, owned.funcCallQuery, { .reason = SuspendReason::kOther });  // DIVERGENCE: parked by the suspended stack manager, retried every `Update` like vanilla
			std::swap(vmInterface->stacksToSuspend, vmInterface->stacksToResume);
			std::swap(vmInterface->stacksToSuspendOverflow, vmInterface->stacksToResumeOverflow);
		}
	}
}
