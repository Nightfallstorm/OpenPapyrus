#include "VirtualMachine.h"
#include "profile/Control.h"
#include "profile/StackAccess.h"
#include "profile/Checked.h"
#include "profile/EventAccess.h"

#include <immintrin.h>
#include "REX/W32/KERNEL32.h"
#include <utility>
#include <unordered_set>

#include "RE/N/NativeFunctionBase.h"
#include "../../../../include/OpenPapyrusNative.h"
#include "RawFuncCallQuery.h"
#include "ScriptFunction.h"
#include "engine/BSScript/LinkerProcessor.h"
#include "engine/BSScript/Util.h"
#include "engine/Stack/Memory/SlabMemoryPagePolicy.h"
#include "engine/TLSTaskFlagGuard.h"
#include "engine/VRPlayroom.h"

#include "SKSE/Impl/Util.h"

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
		// DIVERGENCE: vanilla only advanced `cur` when nothing was erased, and ended the pass when `cur` came back to the saved cursor.
		// After an erase at the starting cursor `cur == a_cursor` still held, so the pass stopped after a single release and the rest of
		// the cleanup budget went unused (the bug GC Bug Fix patches in ProcessArrayCleanup/ProcessObjectCleanup).
		// Count the elements still to examine in this lap instead: an erase shifts the next element into `cur` (examined next, nothing
		// skipped), a kept element advances `cur`, and the lap ends after every element present at the start was examined exactly once.
		// The saved cursor is no longer compared, so erases before it (which shift it) or at the end (which clamp it) cannot end the lap early.
		auto remaining = a_array.size();
		while (!empty && remaining > 0) {
			--remaining;
			if (a_shouldErase(a_array[cur])) {
				a_array.erase(&a_array[cur]);  // the smart pointer releases the array's reference (original: decrement + free on zero)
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
			// DIVERGENCE: A retried query can now choose its caller after having released it.
			return !a_next || a_next->GetOwningStack() == a_stack || a_next->TryLockToStack(a_stack);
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
		it = a_attachedScripts.find(a_handle);  // the release may have changed the map
		if (it == a_attachedScripts.end()) return;

		if (!a_onlyDiskLoaded) {
			// Pinned released everything already, no need to loop
			a_attachedScripts.erase(it); return;
		}

		auto& live = it->second;
		for (const auto& released : pinnedScripts) {
			if (!released.DiskLoaded()) continue;

			for (auto& entry : live) {
				if (entry.get() == released.get()) {
					live.erase(&entry);
					break;
				}
			}
		}
		if (live.empty()) a_attachedScripts.erase(it);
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
		ReloadListBuilder(const Engine::BSScript::Internal::VirtualMachine& a_vm, const BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>* a_objectMap, const BSTSet<BSFixedString>& a_changedClasses, BSScrapArray<BSFixedString>& a_out) :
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

		const Engine::BSScript::Internal::VirtualMachine&                 vm;
		const BSTHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>* objectMap;
		const BSTSet<BSFixedString>&                                      changedClasses;
		BSScrapArray<BSFixedString>&                                      out;
		std::unordered_map<const char*, std::unique_ptr<ReloadNode>>      nodes;
		std::unordered_set<const char*>                                   visited;
	};
}

namespace Engine::BSScript::Internal
{
	// DIVERGENCE: Copy metadata at the actual dispatch site, including update-thread handoffs.
	namespace profile = OpenPapyrus::Profile;
	namespace lifecycle = OpenPapyrus::Lifecycle;
	namespace control = OpenPapyrus::Control;
	static control::WaitRegistry observedWaits;

	static bool Checkpoint(VirtualMachine* vm, uint32_t point)
	{
		if (!control::Enabled(point)) {
			return true;
		}
		struct Window
		{
			bool saved{ control::atCheckpoint };
			Window() { control::atCheckpoint = true; }
			~Window() { control::atCheckpoint = saved; }
		} window;
		OP_Site site{};
		site.vm = vm;
		site.point = point;
		control::Decision decision;
		if (decision.Select(site) == OP_DENY_SAVE) {
			decision.Settle(OP_COMMIT);
			return false;
		}
		return true;
	}

	// DIVERGENCE: Both dispatch paths report the actual invocation on its executing thread.
	static IFunction::CallResult ObserveCall(VirtualMachine* vm, const BSTSmartPointer<Stack>& stack,
		IFunction* fn, ErrorLogger* logger, bool tasklet, bool& held)
	{
		auto invoke = [&] {
			// Both routes reach this point after any hold/replay decision. The
			// active executor owns the complete frame chain until Call begins.
			if (lifecycle::Enabled(OP_PROFILE_ENTRY)) {
				lifecycle::Dispatch entry;
				entry.Start(OP_PROFILE_ENTRY, vm, stack.get(), stack->stackID, stack->frames,
					nullptr, stack->top, fn->GetObjectTypeName().c_str(), fn->GetName().c_str());
				entry.Finish(OP_OK);
			}
			if (lifecycle::Enabled(OP_CPU_SLICE) && fn->GetIsNative()) {
				lifecycle::Dispatch cpu;
				cpu.Start(OP_CPU_SLICE, vm, stack.get(), stack->stackID, stack->frames, nullptr,
					stack->top, fn->GetObjectTypeName().c_str(), fn->GetName().c_str(), 0, OP_CPU_NATIVE);
				const auto result = fn->Call(stack, logger, reinterpret_cast<RE::BSScript::Internal::VirtualMachine*>(vm), tasklet);
				cpu.Finish(OP_OK, static_cast<int32_t>(result));
				return result;
			}
			return fn->Call(stack, logger, reinterpret_cast<RE::BSScript::Internal::VirtualMachine*>(vm), tasklet);
		};
		// DIVERGENCE: Gate both direct and update-window calls before native side effects.
		if ((!lifecycle::Enabled(OP_NATIVE_CALL) && !control::Enabled(OP_BEFORE_NATIVE)) || !fn->GetIsNative()) {
			return invoke();
		}
		lifecycle::Dispatch call;
		const auto frame = stack->top;
		const auto self = frame && frame->self.IsObject() ? frame->self.GetObject() : nullptr;
		control::Decision gate;
		if (control::Enabled(OP_BEFORE_NATIVE)) {
			OP_Site site{};
			site.point = OP_BEFORE_NATIVE;
			site.ticket.stack_id = stack->stackID;
			site.vm = vm;
			site.stack = stack.get();
			site.frame = frame;
			site.self = self.get();
			site.type = frame ? frame->owningObjectType.get() : nullptr;
			site.name = fn->GetName().c_str();
			site.function = fn;
			site.kind = fn->GetIsStatic() ? OP_STATIC : OP_MEMBER;
			site.depth = stack->frames;
			site.ip = frame && frame->previousFrame ? frame->previousFrame->instructionPointer : 0;
			site.count = frame && frame->size >= fn->GetParamCount() ? fn->GetParamCount() : 0;
			if (frame && site.count) {
				site.args = &frame->GetStackFrameVariable(0, frame->GetPageForFrame());
			}
			const auto action = gate.Select(site);
			held = action == OP_HOLD;
			if (action == OP_REPLAY_VOID) {
				const auto saved = static_cast<IFunction::CallResult>(gate.choice.native_result);
				if (!frame || stack->top != frame || frame->owningFunction.get() != fn ||
					!OpenPapyrus::Native::CanReplayVoid(fn) ||
					(saved != IFunction::CallResult::kCompleted && saved != IFunction::CallResult::kFailedAbort)) {
					gate.Settle(OP_ABORTED);
					return IFunction::CallResult::kFailedAbort;
				}
				stack->returnValue = Variable();
				gate.Settle(OP_COMMIT, static_cast<int32_t>(saved));
				return saved;
			}
			if (action == OP_HOLD) {
				gate.Settle(OP_ROLLBACK);
				return IFunction::CallResult::kFailedRetry;
			}
		}
		call.Start(OP_NATIVE_CALL, vm, stack.get(), stack->stackID, stack->frames,
			self.get(), frame, fn->GetObjectTypeName().c_str(), fn->GetName().c_str());
		const auto result = invoke();
		gate.Settle(OP_COMMIT, static_cast<int32_t>(result));
		const bool failed = result == IFunction::CallResult::kFailedRetry || result == IFunction::CallResult::kFailedAbort;
		call.Finish(failed ? OP_FAILED : OP_OK, static_cast<int32_t>(result));
		return result;
	}

	static uint32_t TerminalFlags(const Stack& stack) noexcept
	{
		return (stack.state == Stack::State::kFinished ? uint32_t(OP_STACK_FINISHED) : 0u) |
			(!stack.frames && !stack.top ? uint32_t(OP_STACK_EMPTY) : 0u);
	}

	static void ProfileEntry(const Stack& stack, const IFunction& function) noexcept
	{
		if (profile::Enabled(OP_ENTER | OP_RETURN | OP_SUSPEND | OP_RESUME)) {
			profile::Record(OP_ENTER, stack.stackID, stack.frames, OP_NORMAL,
				function.GetObjectTypeName().c_str(), function.GetStateName().c_str(),
				function.GetName().c_str(), function.GetIsNative());
		}
	}

	VirtualMachine::VirtualMachine(ErrorLogger* a_errorLogger, IMemoryPagePolicy* a_memoryPagePolicy, IObjectHandlePolicy* a_handlePolicy, ObjectBindPolicy* a_objectBindPolicy,
		IFreezeQuery* a_freezeQuery, IStackCallbackSaveInterface* a_stackCallbackSaveInterface, IProfilePolicy* a_profilePolicy, ISavePatcherInterface* a_savePatcherInterface) :
		errorLogger(a_errorLogger), memoryPagePolicy(a_memoryPagePolicy), handlePolicy(a_handlePolicy), objectBindPolicy(a_objectBindPolicy), freezeQuery(a_freezeQuery),
		stackCallbackSaveInterface(a_stackCallbackSaveInterface), profilePolicy(a_profilePolicy), savePatcherInterface(a_savePatcherInterface), linker(LinkerProcessor(errorLogger, &objectTypeMap)), funcMsgQueue(&funcMsgPool),
		suspendedStackManager(this)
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

		// DIVERGENCE: The vanilla memory policy, with vanilla INI options, hands out small pages for each frame, causing N stackframes to be N pages in most cases. This
		// causes longer search times for simple local variable access
		// The new slab policy favors CPU time (minimal page creation/destruction/searching, minimal heap access) at the cost of memory (large pages upfront). Even in extreme, extreme cases, stackframe page allocation
		// should only be a couple MBs which, while memory inefficient, is sufficiently small enough to be worth having for the performance benefits
		memoryPagePolicy = &SlabMemoryPagePolicy::GetSingleton();
		// DIVERGENCE: Optional read-only profiling.
		profile::SetVM(static_cast<IVirtualMachine*>(this));
		// DIVERGENCE: Protect metadata with native guards and attempt the object claim only once.
		control::Install([](const void* vm, void* const* objects, uint32_t count, OP_GroupVisit visit, void* context) -> uint32_t {
			if (!GetOpenPapyrusAPI(OP_ABI_V1)->owns_vm(vm)) {
				return 0;
			}
			auto& owner = *static_cast<VirtualMachine*>(const_cast<void*>(vm));
			control::TryGuard types(owner.typeInfoLock, REX::W32::GetCurrentThreadId());
			if (!types) {
				return 0;
			}
			control::TryGuard resets(owner.objectResetLock, REX::W32::GetCurrentThreadId());
			if (!resets) {
				return 0;
			}
			// DIVERGENCE: Cleanup may change circular fields without acquiring a stack.
			control::TryGuard attached(owner.attachedScriptsLock, REX::W32::GetCurrentThreadId());
			if (!attached) {
				return 0;
			}
			// The Update sweep wakes contenders without synchronous re-entry from this API.
			return control::VisitGroup<Object>(objects, count, [&] { visit(context, objects, count); }) ? 1 : 0;
		}, [](const void* vm, const void* stack, uint32_t id, OP_VMSnapshot* out) -> uint32_t {
			if (!GetOpenPapyrusAPI(OP_ABI_V1)->owns_vm(vm)) {
				return 0;
			}
			const auto& owner = *static_cast<const VirtualMachine*>(vm);
			control::TryGuard frozen(owner.frozenStacksLock, REX::W32::GetCurrentThreadId());
			if (!frozen) {
				return 0;
			}
			control::TryGuard running(owner.runningStacksLock, REX::W32::GetCurrentThreadId());
			if (!running) {
				return 0;
			}
			const auto active = owner.allRunningStacks.find(id);
			const auto waiting = owner.waitingLatentReturns.find(id);
			*out = { lifecycle::Generation(), static_cast<uint32_t>(owner.freezeState.get()), owner.frozenStacksCount,
				static_cast<uint32_t>(owner.allRunningStacks.size()), static_cast<uint32_t>(owner.waitingLatentReturns.size()),
				stack && active != owner.allRunningStacks.end() && active->second.get() == stack,
				stack && waiting != owner.waitingLatentReturns.end() && waiting->second.get() == stack };
			return 1;
		}, [](const void* vm, uint32_t id, OP_StackVisit visit, void* context) -> uint32_t {
			if (!GetOpenPapyrusAPI(OP_ABI_V1)->owns_vm(vm)) {
				return 0;
			}
			const auto& owner = *static_cast<const VirtualMachine*>(vm);
			BSTSmartPointer<Stack> stack;
			OP_Ticket ticket{};
			{
				BSSpinLockGuard running(owner.runningStacksLock);
				const auto it = owner.allRunningStacks.find(id);
				if (it == owner.allRunningStacks.end() || !it->second || !lifecycle::Identify(it->second.get(), id, &ticket)) {
					return 0;
				}
				stack = it->second;
			}
			visit(context, stack.get(), &ticket);
			return 1;
		}, [](const void* vm, uint32_t sources, OP_BindingVisit visit, void* context) -> uint32_t {
			if (!GetOpenPapyrusAPI(OP_ABI_V1)->owns_vm(vm)) {
				return 0;
			}
			const auto& owner = *static_cast<const VirtualMachine*>(vm);
			if (!owner.handlePolicy) {
				return 0;
			}
			const auto generation = lifecycle::Generation();
			control::BindingSnapshot<BSTSmartPointer<Object>, RE::BSScript::IObjectHandlePolicy> view(owner.handlePolicy);
			try {
				control::TryGuard guard(owner.attachedScriptsLock, REX::W32::GetCurrentThreadId());
				if (!guard || generation != lifecycle::Generation()) {
					return 0;
				}
				view.Capture(sources, owner.attachedScripts, owner.objectsAwaitingCleanup);
			} catch (const std::bad_alloc&) {
				return 0;
			}
			if (view.rows.size() > UINT32_MAX || generation != lifecycle::Generation()) {
				return 0;
			}
			visit(context, view.rows.data(), static_cast<uint32_t>(view.rows.size()), generation);
			return 1;
		});
		// DIVERGENCE: Expose only immutable subobjects of this engine's script functions.
		control::InstallAccess([](const void* vm, const void* function, OP_ScriptView* out) -> uint32_t {
			if (!GetOpenPapyrusAPI(OP_ABI_V1)->owns_vm(vm)) {
				return 0;
			}
			return control::ScriptView<ScriptFunction>(static_cast<const IFunction*>(function), out) ? 1 : 0;
		}, [](const void* vm, OP_MetadataVisit visit, void* context) -> uint32_t {
			if (!GetOpenPapyrusAPI(OP_ABI_V1)->owns_vm(vm)) {
				return OP_ACCESS_INVALID;
			}
			const auto& owner = *static_cast<const VirtualMachine*>(vm);
			control::TryGuard guard(owner.typeInfoLock, REX::W32::GetCurrentThreadId());
			if (!guard) {
				return OP_ACCESS_BUSY;
			}
			visit(context);
			return OP_ACCESS_OK;
		}, [](const void* vm, void* const* arrays, uint32_t count, OP_GroupVisit visit, void* context) -> uint32_t {
			if (!GetOpenPapyrusAPI(OP_ABI_V1)->owns_vm(vm)) {
				return 0;
			}
			return control::VisitArrays<RE::BSScript::Array>(arrays, count, REX::W32::GetCurrentThreadId(),
				[&] { visit(context, arrays, count); }) ? 1 : 0;
		});
		control::InstallStacks([](const void* vm, const OP_Ticket* tickets, uint32_t count, OP_StacksVisit visit, void* ctx) -> uint32_t {
			if (!GetOpenPapyrusAPI(OP_ABI_V1)->owns_vm(vm) || !lifecycle::Enabled(OP_TERMINAL)) {
				return OP_ACCESS_INVALID;
			}
			const auto& owner = *static_cast<const VirtualMachine*>(vm);
			control::Inspection inspection;
			if (!inspection.held) {
				return OP_ACCESS_BUSY;
			}
			const auto thread = REX::W32::GetCurrentThreadId();
			control::TryGuard frozen(owner.frozenStacksLock, thread);
			if (!frozen) {
				return OP_ACCESS_BUSY;
			}
			control::TryGuard running(owner.runningStacksLock, thread);
			if (!running) {
				return OP_ACCESS_BUSY;
			}
			std::vector<OP_StackView> rows;
			auto append = [&](uint32_t id, const OP_Ticket* expected) {
				const auto it = owner.allRunningStacks.find(id);
				if (it == owner.allRunningStacks.end() || !it->second) {
					return false;
				}
				auto* stack = it->second.get();
				OP_Ticket live{};
				if (stack->stackID != id || !lifecycle::Identify(stack, id, &live) ||
					(expected && !control::SameTicket(*expected, live))) {
					return false;
				}
				const auto latent = owner.waitingLatentReturns.find(id);
				const bool waiting = latent != owner.waitingLatentReturns.end();
				if (waiting != (stack->state == Stack::State::kWaitingOnLatentFunction)) {
					return false;
				}
				auto* top = stack->top;
				OP_Wait wait{ live, 0, 0, 0 };
				if (waiting) {
					if (latent->second.get() != stack || !top || !stack->frames || top->parent != stack || !top->owningFunction) {
						return false;
					}
					wait = observedWaits.Get(live, top, top->owningFunction.get());
				}
				rows.push_back({ wait, stack, top, stack->frames, static_cast<uint32_t>(stack->state.get()),
					static_cast<uint32_t>(stack->freezeState.get()), static_cast<uint32_t>(owner.freezeState.get()) });
				return true;
			};
			try {
				if (!tickets) {
					rows.reserve(owner.waitingLatentReturns.size());
					for (const auto& entry : owner.waitingLatentReturns) {
						if (!append(entry.first, nullptr)) {
							return OP_ACCESS_INVALID;
						}
					}
				} else {
					if (count > owner.allRunningStacks.size()) {
						return OP_ACCESS_INVALID;
					}
					rows.reserve(count);
					std::unordered_set<uint32_t> unique;
					for (uint32_t i = 0; i < count; ++i) {
						if (!unique.insert(tickets[i].stack_id).second || !append(tickets[i].stack_id, tickets + i)) {
							return OP_ACCESS_INVALID;
						}
					}
				}
			} catch (const std::bad_alloc&) {
				return OP_ACCESS_BUSY;
			}
			visit(ctx, rows.data(), static_cast<uint32_t>(rows.size()));
			return OP_ACCESS_OK;
		}, [](const void* vm, const OP_Wait* wait, const void* value) -> uint32_t {
			if (!GetOpenPapyrusAPI(OP_ABI_V1)->owns_vm(vm) || !lifecycle::Enabled(OP_TERMINAL)) {
				return OP_ACCESS_INVALID;
			}
			if (control::pathDepth) {
				return OP_ACCESS_BUSY;
			}
			auto& owner = *static_cast<VirtualMachine*>(const_cast<void*>(vm));
			lifecycle::Removals removals;
			control::Inspection inspection;
			if (!inspection.held) {
				return OP_ACCESS_BUSY;
			}
			const auto thread = REX::W32::GetCurrentThreadId();
			control::TryGuard running(owner.runningStacksLock, thread);
			if (!running) {
				return OP_ACCESS_BUSY;
			}
			{
				control::TryGuard frozen(owner.frozenStacksLock, thread);
				if (!frozen || owner.freezeState != VirtualMachine::FreezeState::kNotFrozen) {
					return OP_ACCESS_BUSY;
				}
			}
			const auto id = wait->ticket.stack_id;
			const auto it = owner.waitingLatentReturns.find(id);
			const auto active = owner.allRunningStacks.find(id);
			if (it == owner.waitingLatentReturns.end() || active == owner.allRunningStacks.end() ||
				!it->second || it->second.get() != active->second.get()) {
				return OP_ACCESS_INVALID;
			}
			auto* stack = it->second.get();
			auto* top = stack->top;
			OP_Ticket ticket{};
			const auto& result = *static_cast<const Variable*>(value);
			if (stack->stackID != id || stack->state != Stack::State::kWaitingOnLatentFunction ||
				!top || !stack->frames || top->parent != stack || !top->owningFunction ||
				!lifecycle::Identify(stack, id, &ticket) ||
				!observedWaits.Match(*wait, ticket, top, top->owningFunction.get()) ||
				!(top->owningFunction->GetReturnType() == result.GetType())) {
				return OP_ACCESS_INVALID;
			}
			// Keep the recursive running lock through the ordinary removal and return.
			inspection.Release();
			owner.ReturnFromLatent(id, result);
			return OP_ACCESS_OK;
		});
		lifecycle::SetResolver([](const void* vm, const void* stack, uint32_t id, OP_Ticket* out) -> uint32_t {
			if (!GetOpenPapyrusAPI(OP_ABI_V1)->owns_vm(vm)) {
				return 0;
			}
			const auto& owner = *static_cast<const VirtualMachine*>(vm);
			BSSpinLockGuard guard(owner.runningStacksLock);
			const auto it = owner.allRunningStacks.find(id);
			if (it == owner.allRunningStacks.end() || it->second.get() != stack) {
				return 0;
			}
			return lifecycle::Identify(stack, id, out);
		});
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
		errorLogger->PostErrorImpl(message, a_severity);
	}

	void VirtualMachine::Update(float a_budget)
	{
		OpenPapyrus::Control::Execution executionScope;
		// DIVERGENCE: Scope of the VM entry, including early returns.
		lifecycle::Dispatch scope;
		if (lifecycle::Enabled(OP_UPDATE)) {
			scope.Start(OP_UPDATE, this, nullptr, 0, 0, nullptr, nullptr, nullptr, nullptr);
		}
		// DIVERGENCE: Dispatch terminal snapshots after nested VM guards unwind.
		lifecycle::Removals removals;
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
			BSSpinLockGuard freezeGuard(frozenStacksLock);
			const bool      isFreezingOrFrozen = freezeState == FreezeState::kFreezing || freezeState == FreezeState::kFrozen;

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


				// DIVERGENCE: Update window. Opens before any process loop runs, tasklet workers can hand natives over from here on. The message queue runs last
				// and its tail serves them (see ProcessUpdateWindow). Nothing else waits on the workers, so the loops in between simply leave hand-overs pending
				OpenUpdateWindow();

				ProcessResetQueue(resetBudget);

				ProcessResumeQueue(resumeBudget, event.suspendedStacksCount);

				ProcessArrayCleanup(arrayCleanupBudget);

				ProcessObjectCleanup(objectCleanupBudget, event.detachedObjectCount);

				ProcessMessageQueue(messageBudget, a_budget, updateStart, event.runningStacksCount, event.functionMsgCount);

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
		OpenPapyrus::Control::Execution executionScope;
		// DIVERGENCE: Tasklet execution is separated from the VM, so must halt here
		// ReloadType may not need this, it is a pre-caution more than anything
		TaskletExecutionGuard taskletGuard(taskletManager);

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
		const BSTSmartPointer           type(a_object->type);
		BSTSmartPointer<ObjectTypeInfo> foundType;
		BSTSmartPointer<IFunction>      foundFunc;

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
		// DIVERGENCE: Scope of the VM entry, including early returns.
		lifecycle::Dispatch scope;
		if (lifecycle::Enabled(OP_SET_PROPERTY)) {
			scope.Start(OP_SET_PROPERTY, this, nullptr, 0, 0, a_obj.get(), nullptr, nullptr, a_propertyName);
		}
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
		// DIVERGENCE: Scope of the VM entry, including early returns.
		lifecycle::Dispatch scope;
		if (lifecycle::Enabled(OP_GET_PROPERTY)) {
			scope.Start(OP_GET_PROPERTY, this, nullptr, 0, 0, a_obj.get(), nullptr, nullptr, a_propertyName);
		}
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

	__declspec(noinline) void VirtualMachine::SendEvent(VMHandle a_handle, const BSFixedString& a_eventName, IFunctionArguments* a_args)
	{
		// DIVERGENCE: Isolate nested sends and direct dispatch during argument packing.
		control::EventScope send(reinterpret_cast<uintptr_t>(_ReturnAddress()), a_handle);
		// DIVERGENCE: Scope of the VM entry, including early returns.
		lifecycle::Dispatch scope;
		if (lifecycle::Enabled(OP_SEND)) {
			scope.Start(OP_SEND, this, nullptr, 0, 0, nullptr, nullptr, nullptr, a_eventName.c_str(), a_handle);
		}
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
			control::EventScope::Link direct(send, this, std::addressof(object), std::addressof(callback));
			DispatchMethodCall1(object, a_eventName, a_args, callback);
		}
	}

	void VirtualMachine::SendEventAll(const BSFixedString& a_eventName, IFunctionArguments* a_args)
	{
		// DIVERGENCE: Isolate nested sends and direct dispatch during argument packing.
		control::EventScope broadcast;
		// DIVERGENCE: Scope of the VM entry, including early returns.
		lifecycle::Dispatch scope;
		if (lifecycle::Enabled(OP_SEND_ALL)) {
			scope.Start(OP_SEND_ALL, this, nullptr, 0, 0, nullptr, nullptr, nullptr, a_eventName.c_str());
		}
		BSSpinLockGuard guard(attachedScriptsLock);

		for (const auto& [handle, scripts] : attachedScripts) {
			SendEvent(handle, a_eventName, a_args);
		}
	}

	bool VirtualMachine::DispatchStaticCall(const BSFixedString& a_className, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		// DIVERGENCE: Dispatch terminal snapshots after nested VM guards unwind.
		lifecycle::Removals removals;
		BSTSmartPointer<ObjectTypeInfo> type = nullptr;
		if (!GetScriptObjectType1(a_className, type)) {
			return false;
		}

		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		BSTSmartPointer<IFunction> method = nullptr;

		// DIVERGENCE: Skyrim does not check the lookup result and crashes when the function is not found
		type->LookupStaticFunction(a_fnName, method, true);
		if (method == nullptr) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Static function %s not found on object %s, call ignored.", a_fnName.c_str(), a_className.c_str());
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
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Unable to call static function %s on object %s due to stack creation failure or queue full, call ignored.",
				a_fnName.c_str(), a_className.c_str());
			CleanupStack(stack);
			return false;
		}
		return true;
	}

	bool VirtualMachine::DispatchMethodCall1(BSTSmartPointer<Object>& a_obj, const BSFixedString& a_fnName, IFunctionArguments* a_args, BSTSmartPointer<IStackCallbackFunctor>& a_result)
	{
		// DIVERGENCE: Isolate nested sends and direct dispatch during argument packing.
		const auto origin = control::EventScope::Take(this, std::addressof(a_obj), std::addressof(a_result));
		control::EventScope dispatchScope;
		// DIVERGENCE: Dispatch terminal snapshots after nested VM guards unwind.
		lifecycle::Removals removals;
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

		// DIVERGENCE: Only this packed recipient is eligible for suppression.
		control::Decision recipient;
		if (control::Enabled(OP_RECEIVER)) {
			OP_ReceiverSite recipientSite{ {}, origin.pc, origin.handle };
			auto& site = recipientSite.site;
			site.point = OP_RECEIVER;
			site.vm = this;
			site.kind = OP_MEMBER;
			site.self = a_obj.get();
			site.type = type.get();
			site.function = method.get();
			site.name = a_fnName.c_str();
			site.callback = a_result.get();
			site.args = argsArray.data();
			site.count = static_cast<uint32_t>(argsArray.size());
			if (recipient.Select(site) == OP_SKIP) {
				recipient.Settle(OP_COMMIT);
				return true;
			}
		}

		Variable selfVar{};
		selfVar.SetObject(a_obj);
		auto query = BSTSmartPointer(new RawFuncCallQuery(IFuncCallQuery::CallType::kMember, type, a_fnName, selfVar, argsArray));

		BSTSmartPointer<Stack> stack = nullptr;
		// CreateStack
		CreateStack(Stack::StackType::kNormal, a_result, stack);

		// QueueFunctionCall
		bool queued = stack != nullptr && QueueFunctionCall(stack, query);
		recipient.Settle(queued ? OP_COMMIT : OP_ROLLBACK);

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
		// DIVERGENCE: Isolate nested sends and direct dispatch during argument packing.
		control::EventScope dispatchScope;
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
		OpenPapyrus::Control::Execution executionScope;
		// DIVERGENCE: Dispatch terminal snapshots after nested VM guards unwind.
		lifecycle::Removals removals;
		BSSpinLockGuard guard(runningStacksLock);

		auto it = allRunningStacks.find(a_stackID);
		if (it == allRunningStacks.end()) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "error: Received a latent return for stack %d, but stack is no longer running - ignoring.", a_stackID);
			return;
		}

		const auto stack = it->second;

		it = waitingLatentReturns.find(a_stackID);
		if (it == waitingLatentReturns.end()) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostError(errorLogger, stack.get(), Severity::kError, "Received a latent return for stack %d, but stack is not waiting on a latent - ignoring.", a_stackID);
			return;
		}

		auto waitingStack = it->second;
		observedWaits.Forget(a_stackID);
		waitingLatentReturns.erase(it);
		// DIVERGENCE: Optional read-only profiling.
		if (profile::Enabled()) {
			profile::Record(OP_RESUME, stack->stackID, stack->frames, OP_LATENT);
		}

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
		// DIVERGENCE: Scope of the VM entry, including early returns.
		lifecycle::Dispatch scope;
		if (lifecycle::Enabled(OP_BIND)) {
			scope.Start(OP_BIND, this, nullptr, 0, 0, a_objPtr.get(), nullptr, nullptr, nullptr, a_handle);
		}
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

		// Second, get or create the new VMHandle script array
		it = attachedScripts.find(a_handle);
		if (it == attachedScripts.end()) {
			auto newScripts = BSTSmallSharedArray<AttachedScript>();
			it = attachedScripts.emplace(a_handle, newScripts).first;
		}

		// Third, push the new object and move handles
		auto& handleScripts = it->second;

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
		// DIVERGENCE: Paired even if the object is already queued.
		lifecycle::Dispatch scope;
		if (lifecycle::Enabled(OP_UNBIND)) {
			scope.Start(OP_UNBIND, this, nullptr, 0, 0, a_objPtr.get());
		}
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
		// DIVERGENCE: Dispatch terminal snapshots after nested VM guards unwind.
		lifecycle::Removals removals;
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
		OpenPapyrus::Control::Execution executionScope;
		// DIVERGENCE: Tasklet execution is separated from the VM, so must halt here
		// SaveGame normally runs after all stacks are frozen, which effectively halts tasklet execution in both engines.
		// This guard is more of a fail-safe just in case
		TaskletExecutionGuard guard(taskletManager);
		// DIVERGENCE: Observe the VM transaction while tasklet execution is stopped.
		lifecycle::Dispatch transaction;
		transaction.Start(OP_SAVE, this);
		if (control::Enabled(OP_SAVE_CHECK)) {
			control::Decision check;
			OP_Site site{};
			site.vm = this;
			site.point = OP_SAVE_CHECK;
			if (check.Select(site) == OP_DENY_SAVE) {
				check.Settle(OP_COMMIT);
				transaction.Finish(OP_FAILED, 0);
				return false;
			}
		}
		lifecycle::Removals removals;
		PrepareForSave();
		if (!Checkpoint(this, OP_SAVE_READY)) {
			transaction.Finish(OP_FAILED, 0);
			return false;
		}

		// Saving and Loading is very large logic-wise. Porting it here greatly pollutes the code without significant meaningful benefit, as
		// we must remain fully save-agnostic (users can install or uninstall the mod without impacting saves)
		// The full save/load logic (mostly AI generated) is in commit 1c440093af4d5f9a18b0e997b4870c9def03157c
		static const auto original = reinterpret_cast<bool (*)(IVMSaveLoadInterface*, SaveStorageWrapper*, SkyrimScript::SaveFileHandleReaderWriter*, bool)>(
			reinterpret_cast<const std::uintptr_t*>(VTABLE_BSScript__Internal__VirtualMachine[2].address())[1]);

		const bool result = original(static_cast<IVMSaveLoadInterface*>(this), a_wrapper, a_handle, a_bForceResetState);
		transaction.Finish(result ? OP_OK : OP_FAILED, result ? 1 : 0);
		return result;
	}

	bool VirtualMachine::LoadGame(LoadStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool* a_loadOk, bool* a_saveInvalid)
	{
		OpenPapyrus::Control::Execution executionScope;
		// DIVERGENCE: Tasklet execution is separated from the VM, so must halt here
		// LoadGame normally loads the freeze state from the save, which in effect has all stacks paused anyway
		// This guard is more of a fail-safe just in case
		TaskletExecutionGuard guard(taskletManager);
		// DIVERGENCE: Observe the VM transaction while tasklet execution is stopped.
		lifecycle::Dispatch transaction;
		transaction.Start(OP_LOAD, this);
		lifecycle::Removals removals;

		// Saving and Loading is very large logic-wise. Porting it here greatly pollutes the code without significant meaningful benefit, as
		// we must remain fully save-agnostic (users can install or uninstall the mod without impacting saves)
		// The full save/load logic (mostly AI generated) is in commit 1c440093af4d5f9a18b0e997b4870c9def03157c
		static const auto original = reinterpret_cast<bool (*)(IVMSaveLoadInterface*, LoadStorageWrapper*, SkyrimScript::SaveFileHandleReaderWriter*, bool*, bool*)>(
			reinterpret_cast<const std::uintptr_t*>(VTABLE_BSScript__Internal__VirtualMachine[2].address())[2]);

		{
			BSSpinLockGuard running(runningStacksLock);
			observedWaits.Clear();
		}
		const bool result = original(static_cast<IVMSaveLoadInterface*>(this), a_wrapper, a_handle, a_loadOk, a_saveInvalid);
		uint32_t flags{};
		if (result && a_loadOk && a_saveInvalid) {
			flags = OP_LOAD_FLAGS_VALID | (*a_loadOk ? uint32_t(OP_LOAD_OK) : 0u) |
				(*a_saveInvalid ? uint32_t(OP_SAVE_INVALID) : 0u);
		}
		if (flags == (OP_LOAD_FLAGS_VALID | OP_LOAD_OK)) {
			Checkpoint(this, OP_LOAD_READY);
		}
		transaction.Finish(result ? OP_OK : OP_FAILED, result ? 1 : 0, flags);
		return result;
	}

	void VirtualMachine::MarkSaveInvalid(BSStorage* a_storage)
	{
		static const auto original = reinterpret_cast<void (*)(IVMSaveLoadInterface*, BSStorage*)>(
			reinterpret_cast<const std::uintptr_t*>(VTABLE_BSScript__Internal__VirtualMachine[2].address())[3]);

		original(static_cast<IVMSaveLoadInterface*>(this), a_storage);
	}

	std::uint16_t VirtualMachine::GetSaveGameVersion()
	{
		return saveGameVersion;
	}

	void VirtualMachine::CleanupSave()
	{
		static const auto original = reinterpret_cast<void (*)(IVMSaveLoadInterface*)>(
			reinterpret_cast<const std::uintptr_t*>(VTABLE_BSScript__Internal__VirtualMachine[2].address())[5]);

		original(static_cast<IVMSaveLoadInterface*>(this));
	}

	// TODO: Maybe named CleanupLoad?
	void VirtualMachine::CleanupObjects()
	{
		static const auto original = reinterpret_cast<void (*)(IVMSaveLoadInterface*)>(
			reinterpret_cast<const std::uintptr_t*>(VTABLE_BSScript__Internal__VirtualMachine[2].address())[6]);

		original(static_cast<IVMSaveLoadInterface*>(this));
	}

	void VirtualMachine::DropAllRunningData()
	{
		OpenPapyrus::Control::Execution executionScope;
		// DIVERGENCE: Tasklet manager runs VM tasks independently of framerate or other barriers, so we must manually stop them here
		TaskletExecutionGuard taskletGuard(taskletManager);
		// DIVERGENCE: Observe the VM transaction while tasklet execution is stopped.
		lifecycle::Dispatch transaction;
		transaction.Start(OP_DROP, this);
		lifecycle::Removals removals;
		taskletManager.ClearAllTasks();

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

			// DIVERGENCE: SuspendedStackManager will hold the vast majority of suspended stacks, they must be cleared here
			suspendedStackManager.ExtractAllSuspendedStacks();  // Local vector will go out of scope and self-clean
		}

		{
			BSSpinLockGuard guard(runningStacksLock);
			for (auto& [stackID, stack] : allRunningStacks) {
				if (stack != nullptr) {
					// DIVERGENCE: Capture the pre-reset state before any frames are popped.
					removals.Capture(this, stack.get(), stackID, stack->frames, TerminalFlags(*stack), OP_INVALIDATED);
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
			// DIVERGENCE: Invalidate frame identities before stack IDs can be reused.
			profile::Reset();
			lifecycle::Advance();
			observedWaits.Clear();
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
		static const auto original = reinterpret_cast<bool (*)(IVMSaveLoadInterface*, LoadStorageWrapper*, VMHandle&)>(
			reinterpret_cast<const std::uintptr_t*>(VTABLE_BSScript__Internal__VirtualMachine[2].address())[0xE]);

		return original(static_cast<IVMSaveLoadInterface*>(this), a_wrapper, a_outHandle);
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
		// DIVERGENCE: Tasklet manager runs VM tasks independently of framerate or other barriers, so we must manually stop them here before printing state
		TaskletExecutionGuard guard(taskletManager);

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
		// DIVERGENCE: The tasklet manager handles all VM tasks now
		taskletManager.PushTask(a_tasklet);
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
		OpenPapyrus::Control::Execution executionScope;
		// DIVERGENCE: Dispatch terminal snapshots after nested VM guards unwind.
		lifecycle::Removals removals;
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
		observedWaits.Forget(a_stackID);
		waitingLatentReturns.insert_or_assign(a_stackID, stack);
		// DIVERGENCE: Optional read-only profiling.
		if (profile::Enabled()) {
			profile::Record(OP_SUSPEND, stack->stackID, stack->frames, OP_LATENT);
		}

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
			// DIVERGENCE: distinguish fallback None from a successful void return, even after parking.
			if (a_stack->owningTasklet && a_stack->top) {
				auto* tasklet = reinterpret_cast<CodeTasklet*>(a_stack->owningTasklet.get());
				tasklet->callFailed = true;
			}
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
			FormatAndPostError(errorLogger, a_stack, Severity::kError, "Stack overflow - returning None");
			return failCall();
		}

#ifdef ENABLE_SKYRIM_VR
		// DIVERGENCE: Non-playroom scripts do not get to run while the VRPlayroom is loaded
		// Many mods run as-if the playroom is the actual game world/session, which causes subtle breakages
		// Those scripts stay paused while the player is in the playroom
		if (VR::IsPlayroomActive()) {
			if (!IsVRPlayroomQuestInStack(a_stack, a_query)) {
				// Non-playroom script. Keep it parked
				a_stack->state = Stack::State::kRetryCall;
				SuspendStack(a_stack, a_query, { .reason = SuspendReason::kWaitingPlayroomVR });
				return FunctionCallStatus::kStalled;
			}
		}
#endif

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
			FormatAndPostError(errorLogger, a_stack, Severity::kError, "Unable to obtain function call information - returning None");
			return failCall();
		}

		// DIVERGENCE: Select once per actual resolution attempt, never during diagnostic decoding.
		control::Decision resolution;
		const bool controlled = control::Enabled(OP_CODE | OP_RAW);
		if (controlled) {
			const auto code = dynamic_cast<CodeTasklet*>(a_query.get());
			const auto raw = !code && dynamic_cast<RawFuncCallQuery*>(a_query.get());
			if ((code && code->stack == a_stack.get() && code->topFrame == a_stack->top && a_stack->top) || raw) {
				OP_Site site{};
				site.point = code ? OP_CODE : OP_RAW;
				site.kind = static_cast<uint32_t>(callType) + 1;
				site.ticket.stack_id = a_stack->stackID;
				site.vm = this;
				site.stack = a_stack.get();
				site.depth = a_stack->frames;
				if (code) {
					site.frame = a_stack->top;
					site.function = a_stack->top->owningFunction.get();
					site.ip = a_stack->top->instructionPointer;
					RE::BSScript::BSBitReader op(code->instructionDataStart, site.ip);
					site.opcode = static_cast<uint32_t>(op.readRawBits(6));
				}
				site.self = functionSelf.IsObject() ? functionSelf.GetObject().get() : nullptr;
				site.type = objectTypeInfo.get();
				site.name = fnName.c_str();
				site.args = args.data();
				site.count = static_cast<uint32_t>(args.size());
				site.callback = a_stack->callback.get();
				Variable output{};
				const auto action = resolution.Select(site, &output);
				if (action == OP_FAIL_CALL) {
					resolution.Settle(OP_ABORTED);
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Call handler aborted %s", fnName.c_str());
					return failCall();
				}
				if (action == OP_HANDLE) {
					a_stack->returnValue = output;
					resolution.Settle(OP_COMMIT);
					return AttemptFunctionReturn(a_stack, false, a_callingFromTasklets) ? FunctionCallStatus::kComplete : FunctionCallStatus::kStalled;
				}
				if (action == OP_REDIRECT) {
					if (resolution.choice.target_kind) {
						callType = static_cast<IFuncCallQuery::CallType>(resolution.choice.target_kind - 1);
					}
					if (resolution.choice.static_type) {
						objectTypeInfo = BSTSmartPointer(static_cast<ObjectTypeInfo*>(const_cast<void*>(resolution.choice.static_type)));
						functionSelf = Variable();
						callType = IFuncCallQuery::CallType::kStatic;
					} else if (resolution.choice.receiver) {
						const auto next = BSTSmartPointer(static_cast<Object*>(const_cast<void*>(resolution.choice.receiver)));
						if (!next->type || !next->valid) {
							resolution.Settle(OP_ROLLBACK);
							return failCall();
						}
						objectTypeInfo = next->type;
						functionSelf.SetObject(next, objectTypeInfo->GetRawType());
					}
					if (resolution.choice.args) {
						const auto values = static_cast<const Variable*>(resolution.choice.args);
						BSScrapArray<Variable> copies;
						copies.reserve(resolution.choice.count);
						for (uint32_t index = 0; index < resolution.choice.count; ++index) {
							copies.push_back(values[index]);
						}
						args.clear();
						args.reserve(copies.size());
						for (const auto& value : copies) {
							args.push_back(value);
						}
					}
					if (resolution.choice.name && *resolution.choice.name) {
						fnName = BSFixedString(resolution.choice.name);
					}
				}
			}
		}

		// DIVERGENCE: Optional read-only profiling.
		if (profile::Enabled(OP_ATTEMPT)) {
			profile::Record(OP_ATTEMPT, a_stack->stackID, a_stack->frames + 1, OP_NORMAL,
				objectTypeInfo ? objectTypeInfo->GetName() : nullptr, "", fnName.c_str());
		}
		// Publish only after the controller has rolled back its reservation. A worker
		// may retry immediately. Already settled decisions have no outstanding token.
		const auto QueueFunctionCall = [&](const auto& stack, const auto& query) {
			resolution.Settle(OP_ROLLBACK);
			return this->QueueFunctionCall(stack, query);
		};
		const auto SuspendStack = [&](const auto& stack, const auto& query, const SuspendedStackManager::SuspendDetails& details) {
			resolution.Settle(OP_ROLLBACK);
			this->SuspendStack(stack, query, details);
		};

		// Check 2: Null object on non-static method
		const auto selfIsNull = !functionSelf.IsObject() || functionSelf.GetObject() == nullptr;
		if (callType != IFuncCallQuery::CallType::kStatic && selfIsNull) {
			FormatAndPostError(errorLogger, a_stack, Severity::kError, "Cannot call %s() on a None object, aborting function call", fnName.c_str());
			resolution.Settle(OP_ROLLBACK);
			return failCall();
		}

		// Check 3: Call on invalid object
		if (!selfIsNull && !functionSelf.GetObject()->valid) {
			FormatAndPostError(errorLogger, a_stack, Severity::kError, "%s.%s() being called on an invalid object, aborting function call", typeName(), fnName.c_str());
			resolution.Settle(OP_ROLLBACK);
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
					// Initializing stacks should not wait for themselves to initialize, they are miscellaneous
					auto suspendReason = isInitializeStack ? SuspendReason::kOther : SuspendReason::kObjectInit;
					SuspendStack(a_stack, a_query, { .reason = suspendReason, .object = selfObj });
					return FunctionCallStatus::kStalled;
				}

				QueueFunctionCall(a_stack, a_query);
				return FunctionCallStatus::kStalled;
			}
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
			resolution.Settle(OP_ROLLBACK);
			return failCall();
		};

		BSTSmartPointer<ObjectTypeInfo> targetTypeInfo = nullptr;
		BSTSmartPointer<IFunction>      function = nullptr;
		switch (callType) {
		case IFuncCallQuery::CallType::kMember:
			{
				if (!GetMemberMethod(objectTypeInfo, fnName, functionSelf.GetObject()->currentState, targetTypeInfo, function)) {
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Method %s not found on %s. Aborting call and returning None", fnName.c_str(), typeName());
					return abortCall();
				}
				functionSelf.SetObject(functionSelf.GetObject(), targetTypeInfo->GetRawType());
				break;
			}
		case IFuncCallQuery::CallType::kStatic:
			{
				if (objectTypeInfo != nullptr) {
					objectTypeInfo->LookupStaticFunction(fnName, function, true);
				}

				if (function == nullptr) {
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Static function %s not found on object %s. Aborting call and returning None", fnName.c_str(), typeName());
					return abortCall();
				}
				break;
			}
		case IFuncCallQuery::CallType::kGetter:
		case IFuncCallQuery::CallType::kSetter:
			{
				PropertyTypeInfo propertyTypeInfo{};
				if (objectTypeInfo == nullptr || !objectTypeInfo->GetPropertyInfo(fnName.c_str(), targetTypeInfo, propertyTypeInfo)) {
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Property %s not found on %s. Aborting call and returning None", fnName.c_str(), typeName());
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
						callType == IFuncCallQuery::CallType::kGetter ? "getter" : "setter", fnName.c_str(), typeName());

					return abortCall();
				}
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
		const bool functionCallableFromTasklets = function->CanBeCalledFromTasklets() && !function->GetIsNative();

		// DIVERGENCE: Update window. While the window is open, a tasklet hands its non-tasklet native to the update thread instead of queueing it for the next Update.
		// `a_callingFromTasklets` can also be true on the update thread (`PapyrusVM.ShallowClone`), which would then wait for itself, so check for a real worker
		const bool handOverToUpdateThread = a_callingFromTasklets && !functionCallableFromTasklets && TaskletManager::IsWorkerThread() && IsUpdateWindowOpen();

		if (!a_callingFromTasklets || functionCallableFromTasklets || handOverToUpdateThread) {
			if (!ValidateSignatureAndFixupNones(function, args, errorLogger, a_stack)) {
				return abortCall();
			}

			switch (a_stack->PushFrame(function, objectTypeInfo, functionSelf, args)) {
			case IMemoryPagePolicy::AllocationStatus::kSuccess:
				{
					NativeCallResult callResult{};
					if (handOverToUpdateThread) {
						if (!RunNativeOnUpdateThread(a_stack, function, callResult)) {
							// The window closed between the check and the hand-over. Retry may read a different receiver.
							a_stack->PopFrame();
							releaseTakenLock();
							QueueFunctionCall(a_stack, a_query);
							return FunctionCallStatus::kStalled;
						}
					} else {
						if (!a_callingFromTasklets) {
							compatibilityHelper.NoteFunctionCall(function.get(), a_stack);
						}
						// DIVERGENCE: Optional read-only profiling.
						ProfileEntry(*a_stack, *function);
						callResult.status = ObserveCall(this, a_stack, function.get(), errorLogger, a_callingFromTasklets, callResult.held);
					}

					resolution.Settle(callResult.status == IFunction::CallResult::kFailedRetry ? OP_ROLLBACK :
						callResult.status == IFunction::CallResult::kFailedAbort ? OP_ABORTED : OP_COMMIT, static_cast<int32_t>(callResult.status));
					switch (callResult.status) {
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
							// DIVERGENCE: Complete the observed frame before its storage is released.
							if (profile::Enabled()) {
								profile::Record(OP_RETURN, a_stack->stackID, a_stack->frames, OP_RETRY);
							}
							a_stack->PopFrame();
							// A controller may depend on another stack entering the caller.
							// Use the actual gate decision even if the listener has since retired.
							if (functionSelfObject && (callResult.held || controlled)) {
								functionSelfObject->UnlockFromStack(a_stack.get());
							} else {
								releaseTakenLock();
							}
							a_stack->state = Stack::State::kRetryCall;
							SuspendStack(a_stack, a_query, { .reason = SuspendReason::kOther });
							return FunctionCallStatus::kStalled;
						}
					case IFunction::CallResult::kFailedAbort:
						{
							// DIVERGENCE: Complete the observed frame before its storage is released.
							if (profile::Enabled()) {
								profile::Record(OP_RETURN, a_stack->stackID, a_stack->frames, OP_ABORT);
							}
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
					FormatAndPostError(errorLogger, a_stack, Severity::kError, "Unable to push new stack frame to call %s.%s()", typeName(), fnName.c_str());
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

	bool VirtualMachine::AttemptFunctionReturn(const BSTSmartPointer<Stack>& a_stack, bool a_frameCompleted, bool a_callingFromTasklets, bool a_wakeWaiters)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);

		const auto top = a_frameCompleted ? a_stack->top : nullptr;
		const auto topSelfObj = top != nullptr && top->self.IsObject() ? top->self.GetObject() : nullptr;

		const auto stackFrame = a_frameCompleted ? top->previousFrame : a_stack->top;
		const auto stackFrameSelfObj = stackFrame != nullptr && stackFrame->self.IsObject() ? stackFrame->self.GetObject() : nullptr;

		// Pops the finished frame, then either resumes the caller or, with no frames left, completes the stack
		const auto popAndResume = [&] {
			if (a_frameCompleted) {
				// DIVERGENCE: Complete the observed frame before its storage is released.
				if (profile::Enabled()) {
					profile::Record(OP_RETURN, a_stack->stackID, a_stack->frames, OP_NORMAL);
				}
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

	void VirtualMachine::ProcessMessageQueue(float a_budgetMS, float a_updateBudgetMS, std::chrono::steady_clock::time_point a_updateStart, uint32_t& a_outRunningStacksCount, uint32_t& a_outFunctionMsgCount)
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

		// DIVERGENCE: The regular queue logic is done, serve the natives the tasklets handed over for the rest of the Update budget
		ProcessUpdateWindow(a_updateBudgetMS, a_updateStart);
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
			// DIVERGENCE: Suspended stack manager should be included in this stack count
			a_suspendedStacksCount = stacksToSuspendOverflow->size() + stacksToSuspend->size() + stacksToResume->size() + stacksToResumeOverflow->size() + suspendedStackManager.GetCurrentSuspendedStackCount();

#ifdef ENABLE_SKYRIM_VR
			// DIVERGENCE: While in the playroom, non-playroom stacks intentionally park and pause. SuspendedStackCount is `0` to prevent stack dumping or other "large suspended stacks" logic,
			// as the parking is intentional
			if (VR::IsPlayroomActive()) {
				a_suspendedStacksCount = 0;
			}
#endif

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
			AttemptStackResume(suspendedStack, false);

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

		// DIVERGENCE: Suspended stacks is fractured to allow stacks suspending under an object to have more sophisticated logic to
		// unsuspend when the object is available after a typical function call or return. The original suspend queue now only exists for rare suspension from
		// foreign stack manipulation (ex: `SetWaitingOnLatent` from CLIB latent functions or original game logic), so it's expected to stay tiny
		// This VM update loop runs through the suspended stack manager. The manager's more sophisticated unsuspend logic is expected to resolve much faster than vanilla,
		// so it is not given any budget checks
		suspendedStackManager.Update(false);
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

		// DIVERGENCE: Skyrim reports the stack as thawed here, which loses it. Keep it in the frozen list and retry next `Update`
		if (!stackLockClaimed) {
			return false;
		}

		// DIVERGENCE: Skyrim leaves the stack marked as frozen. Set before the push, a worker can run it right away
		a_frozenStack->freezeState = Stack::FreezeState::kUnfrozen;

		if (a_frozenStack->owningTasklet == nullptr) {
			FormatAndPostErrorNoStack(errorLogger, Severity::kError, "Unable to thaw stack (missing tasklet information)");
		} else {
			a_frozenStack->owningTasklet->resumeReason = RE::BSScript::Internal::CodeTasklet::ResumeReason::kRetryInstruction;

			PushTask(reinterpret_cast<CodeTasklet*>(a_frozenStack->owningTasklet.get()));
		}

		return true;
	}

	// DIVERGENCE: Stack suspension now goes through the suspended stack manager. All suspend stacks path are expected to provide details of suspension to allow
	// for more sophisticated unsuspending, instead of the vanilla per-frame retrying of all stacks within a budget
	void VirtualMachine::SuspendStack(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFuncCallQuery>& a_query, const SuspendedStackManager::SuspendDetails& a_details)
	{
		auto suspendedStack = SuspendedStack{ .stack = a_stack, .funcCallQuery = a_query };
		// DIVERGENCE: Optional read-only profiling.
		if (profile::Enabled()) {
			profile::Record(OP_SUSPEND, a_stack->stackID, a_stack->frames, OP_SCHEDULER);
		}
		suspendedStackManager.SuspendStack(suspendedStack, a_details);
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

		// DIVERGENCE: stack ID 0 is never handed out. Vanilla gives ID 0 to the first stack created after a VM reset or a new game (and a
		// loaded save can also leave `nextStackID` at 0). `PapyrusVM.ShallowClone` returns 0 to the child and the child's stack ID to the
		// parent, so a child that owned ID 0 would make the parent believe it is the child.
		if (nextStackID == 0) {
			nextStackID = 1;
			while (allRunningStacks.contains(nextStackID)) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "warning: stack id %d already used - checking next one", nextStackID);
				nextStackID++;
			}
		}

		// Assumption: `nextStackID` passed to the actual creator is valid, as this function loops to find the next free stack ID
		CreateStackImpl(nextStackID, a_type, a_callbackFunctor, a_outStack);
		nextStackID++;
		// DIVERGENCE: also skips 0 when the counter wraps around
		while (nextStackID == 0 || allRunningStacks.contains(nextStackID)) {
			if (nextStackID != 0) {
				FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "warning: stack id %d already used - checking next one", nextStackID);
			}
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
		// DIVERGENCE: Dispatch terminal snapshots after nested VM guards unwind.
		lifecycle::Removals removals;
		if (a_stack == nullptr) {
			return;
		}

		BSSpinLockGuard runningStacksGuard(runningStacksLock);

		const auto it = allRunningStacks.find(a_stack->stackID);
		if (it == allRunningStacks.end()) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
			FormatAndPostErrorNoStack(errorLogger, Severity::kWarning, "warning: stack id %d has already been cleaned up - ignoring cleanup request", a_stack->stackID);
		} else if (it->second.get() == a_stack.get()) {
			// DIVERGENCE: Snapshot the registered lifetime before releasing its last reference.
			const auto flags = TerminalFlags(*a_stack);
			removals.Capture(this, a_stack.get(), a_stack->stackID, a_stack->frames, flags,
				flags == (OP_STACK_FINISHED | OP_STACK_EMPTY) ? OP_REMOVED : OP_DISCARDED);
			allRunningStacks.erase(it);
		}
	}

	void VirtualMachine::DispatchObjectInit(const BSTSmartPointer<Object>& a_object)
	{
		// DIVERGENCE: Dispatch terminal snapshots after nested VM guards unwind.
		lifecycle::Removals removals;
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

		// DIVERGENCE: Also account for suspended stack manager
		const auto suspendedStacks = stacksToSuspend->size() + stacksToSuspendOverflow->size() + stacksToResume->size() + stacksToResumeOverflow->size() + suspendedStackManager.GetCurrentSuspendedStackCount();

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
		// DIVERGENCE: Dispatch terminal snapshots after nested VM guards unwind.
		lifecycle::Removals removals;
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
			currentObjectType->LookupMemberFunction(a_stateName, a_fnName, a_outFunc, true);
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
	void VirtualMachine::AttemptStackResume(SuspendedStack& a_suspendedStack, bool a_callingFromTasklets)
	{
		const auto heldStack = a_suspendedStack.stack;  // original keeps a reference across the dispatch and the next pop

		// In tasklet mode, a woken stack has no running tasklet to carry on once its call or return completes (the tasklet that
		// parked it already exited). This hands the completed call back to the stack's own tasklet (kFunctionReturn + PushTask), the
		// same push the non-tasklet branch of `AttemptFunctionReturn` does itself. Outside tasklet mode that push has already happened
		const auto resumeTaskletAfterReturn = [&] {
			const auto owningTasklet = BSTSmartPointer(reinterpret_cast<CodeTasklet*>(a_suspendedStack.stack->owningTasklet.get()));
			if (owningTasklet == nullptr) {
				FormatAndPostError(errorLogger, a_suspendedStack.stack, Severity::kError, "Unable to resume function (missing tasklet information) - returning None");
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
		// DIVERGENCE: Optional read-only profiling.
			if (profile::Enabled()) {
				profile::Record(OP_RESUME, heldStack->stackID, heldStack->frames, OP_SCHEDULER);
			}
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
	void VirtualMachine::PrepareForSave()
	{
		{
			BSSpinLockGuard guard(suspendQueueLock);
			auto            allSuspendedStacks = suspendedStackManager.ExtractAllSuspendedStacks();
			for (auto& suspendedStack : allSuspendedStacks) {
				const bool pushed = stacksToSuspend->Push(&suspendedStack);
				if (!pushed) {
					stacksToSuspendOverflow->push_back(suspendedStack);
				}
			}
			// After save, vanilla Update loop will poll and retry all suspended stacks, naturally migrating them back to the suspendedStackManager over
			// the next few update loops
		}
	}

	void VirtualMachine::OpenUpdateWindow()
	{
		// Re-entrancy was shown to be possible in https://github.com/Nightfallstorm/OpenPapyrus/issues/26
		// If the window was already left open by a different call, we will leave it open to avoid
		// dropping real waiting requests
		auto expected = UpdateWindow::Closed();
		updateRequests.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
	}

	// Tasklet worker side. The callee frame is already pushed. Returns false (nothing pushed) when the window is closed
	bool VirtualMachine::RunNativeOnUpdateThread(const BSTSmartPointer<Stack>& a_stack, const BSTSmartPointer<IFunction>& a_function, NativeCallResult& a_resultOut)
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

		if (request.failure) {
			std::rethrow_exception(request.failure);
		}
		a_resultOut = { request.result, request.held };
		return true;
	}

	// Update thread side. Runs a list taken from the queue, returns how many calls it ran
	std::uint32_t VirtualMachine::ServeUpdateRequests(UpdateWindow::Request* a_list)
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
			// DIVERGENCE: Always publish completion. Rethrow on the waiting worker without retrying the native.
			try {
				if (compatibilityHelper.IsBlockedForUpdateWindow(request->function, request->stack)) {
					request->result = IFunction::CallResult::kFailedRetry;
				} else {
					compatibilityHelper.NoteFunctionCall(request->function, request->stack);
					// DIVERGENCE: Optional read-only profiling.
					ProfileEntry(*request->stack, *request->function);
					request->result = ObserveCall(this, request->stack, request->function, errorLogger, false, request->held);
				}
			} catch (...) {
				request->failure = std::current_exception();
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
	void VirtualMachine::CloseUpdateWindow()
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

	void VirtualMachine::ProcessUpdateWindow(float a_updateBudgetMS, std::chrono::steady_clock::time_point a_updateStart)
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
}
