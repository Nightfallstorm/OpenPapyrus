#include "Papyrus.h"

#include <ranges>

#include "../../engine/VM/OpenVM.h"

// Current API version. Must be incremented *anytime* the below API changes
static constexpr auto kCurrentPapyrusAPI = 1;

namespace
{
	// Clones a stack
	bool ForkStack(Papyrus::VM* a_vm, BSTSmartPointer<Stack>& a_currentStack, bool fullClone, BSTSmartPointer<Stack>& a_outStack)
	{
		// ----------------------- Guard checks ----------------------------- //
		if (a_currentStack->frames < 2) {
			// ForkStack should only be reachable from a script function calling PapyrusVM native call, so minimum of 2 frames (caller + native call) required
			return false;
		}

		if (a_currentStack->stackType != Stack::StackType::kNormal) {
			// initializer logic for an object is delicate, we don't want clone events to run off an unfinished object as a pre-caution
			return false;
		}

		if (a_currentStack->freezeState == Stack::FreezeState::kFrozen) {
			// Should never happen. If it does, frozen stacks shouldn't undergo cloning
			return false;
		}
		// --------------------------------------------------------------- //

		// First, acquire the stack frames
		std::vector<StackFrame*> stackFrames;
		if (!fullClone) {
			stackFrames.push_back(a_currentStack->top);
			stackFrames.push_back(a_currentStack->top->previousFrame);
		} else {
			auto stackFrame = a_currentStack->top;
			while (stackFrame != nullptr) {
				stackFrames.push_back(stackFrame);
				stackFrame = stackFrame->previousFrame;
			}
		}

		// Second, re-create the stack
		BSTSmartPointer<Stack> childStack;
		BSTSmartPointer<IStackCallbackFunctor> emptyCallbackFunctor;
		Engine::BSScript::Internal::OpenVM::GetSingleton()->CreateStack(a_currentStack->stackType.get(), emptyCallbackFunctor, childStack);
		if (childStack == nullptr) {
			return false;
		}
		childStack->state = a_currentStack->state;
		childStack->freezeState = a_currentStack->freezeState;
		childStack->returnValue = a_currentStack->returnValue;
		childStack->stackType = a_currentStack->stackType;

		bool validStack = true;

		// Third, re-create the stack frames
		for (const auto frame : std::views::reverse(stackFrames)) {
			const auto paramCount = frame->owningFunction->GetParamCount();
			const auto pageHint = a_currentStack->GetPageForFrame(frame);
			BSScrapArray<Variable> variables;
			variables.reserve(paramCount);
			for (std::uint32_t i = 0; i < paramCount; ++i) {
				variables.push_back(frame->GetStackFrameVariable(i, pageHint));
			}

			const auto result = childStack->PushFrame(frame->owningFunction, frame->owningObjectType, frame->self, variables);
			if (result != IMemoryPagePolicy::AllocationStatus::kSuccess) {
				validStack = false;
				break;
			}
			childStack->top->instructionPointer = frame->instructionPointer;
			childStack->top->instructionsValid = frame->instructionsValid;
			const auto childPageHint = childStack->top->GetPageForFrame();
			for (std::uint32_t i = 0; i < frame->size; ++i) {
				childStack->top->GetStackFrameVariable(i, childPageHint) = frame->GetStackFrameVariable(i, pageHint);
			}
		}

		if (!validStack) {
			Engine::BSScript::Internal::OpenVM::GetSingleton()->CleanupStack(childStack);
			return false;
		}

		// Fourth, re-create tasklet
		const auto newTasklet = new Engine::BSScript::Internal::CodeTasklet(childStack.get(), a_vm, a_vm->GetErrorLogger());

		// Finally, set return value and attempt return with manual tasklet pushing
		childStack->returnValue.SetSInt(0);
		if (Engine::BSScript::Internal::OpenVM::GetSingleton()->AttemptFunctionReturn(childStack, true, true)) {
			newTasklet->resumeReason = Engine::BSScript::Internal::CodeTasklet::ResumeReason::kFunctionReturn;
			Engine::BSScript::Internal::OpenVM::GetSingleton()->PushTask(newTasklet);
		}

		a_outStack = childStack;
		return true;
	}
}

namespace Papyrus
{
	std::int32_t GetPapyrusVMVersion(RE::StaticFunctionTag*)
	{
		return kCurrentPapyrusAPI;
	}

	StackID MyStackID(VM*, const StackID a_id, RE::StaticFunctionTag*)
	{
		return a_id;
	}

	StackID ShallowClone(VM* a_vm, StackID a_id, RE::StaticFunctionTag*)
	{
		const auto vm = Engine::BSScript::Internal::OpenVM::GetSingleton();
		BSTSmartPointer<Stack> stack;
		vm->GetStackByID(a_id, stack);
		if (stack == nullptr) {
			return static_cast<StackID>(-1);
		}

		BSTSmartPointer<Stack> childStack;
		const bool success = ForkStack(a_vm, stack, false, childStack);

		return success ? childStack->stackID : static_cast<StackID>(-1);
	}

	bool Bind(VM* a_vm)
	{
		if (!a_vm) {
			logger::critical("couldn't get VM State"sv);
			return false;
		}

		logger::info("Binding PapyrusVM functions..."sv);
		
		BIND(GetPapyrusVMVersion, true);

		logger::info("Registered GetPapyrusVMVersion"sv);

		BIND(MyStackID, true);

		logger::info("Registed MyStackID"sv);

		BIND(ShallowClone, true);

		logger::info("Registed ShallowClone"sv);

		return true;
	}
}
