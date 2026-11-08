#include "ScriptFunction.h"

#include "VirtualMachine.h"

namespace Source::BSScript::Internal
{
	ScriptFunction::ScriptFunction(ScriptFunctionData& data) :
		name(data.name), objName(data.typeName), stateName(data.stateName),
		retType(data.retType), descTable(std::move(data.descTable)), userFlags(data.flags), instructions(data.instructionStream), functionType(data.functionType), isStatic(data.isStatic),
		docString(data.docString), sourceFileName(data.sourceFileName)
	{
		data.instructionStream.instructions = nullptr;

		const auto lineCount = data.debugLines.size();
		lineNumberCount = lineCount;
		lineNumbers = nullptr;
		if (lineCount != 0) {
			lineNumbers = RE::malloc<std::uint16_t>(static_cast<std::size_t>(lineCount) * sizeof(std::uint16_t));
			for (std::uint32_t i = 0; i < lineCount; ++i) {
				const std::uint16_t line = data.debugLines[i];
				lineNumbers[i] = line < 0xFFFF ? static_cast<std::uint16_t>(line) : std::uint16_t{ 0xFFFF };
			}
		}
	}

	ScriptFunction::~ScriptFunction()
	{
		// TODO: `instructions` has manual destruction that clears each argument in the instructions list
		// Currently memory leak those instructions
		instructions = {};
	}

	const BSFixedString& ScriptFunction::GetName() const { return name; }
	const BSFixedString& ScriptFunction::GetObjectTypeName() const { return objName; }
	const BSFixedString& ScriptFunction::GetStateName() const { return stateName; }


	TypeInfo ScriptFunction::GetReturnType() const
	{
		return retType;
	}

	std::uint32_t ScriptFunction::GetParamCount() const { return descTable.paramCount; }

	void ScriptFunction::GetParam(std::uint32_t a_idx, BSFixedString& a_nameOut, RE::BSScript::TypeInfo& a_typeOut) const
	{
		if (a_idx >= descTable.paramCount) {
			a_nameOut = "";
			a_typeOut = TypeInfo();
		} else {
			a_nameOut = descTable.entries[a_idx].first;
			a_typeOut = descTable.entries[a_idx].second;
		}
	}

	std::uint32_t ScriptFunction::GetStackFrameSize() const
	{
		return GetParamCount() + descTable.totalEntries - descTable.paramCount;
	}

	bool                    ScriptFunction::GetIsNative() const { return false; }
	bool                    ScriptFunction::GetIsStatic() const { return isStatic; }
	bool                    ScriptFunction::GetIsEmpty() const { return instructions.numInstructionBits == 0; }
	IFunction::FunctionType ScriptFunction::GetFunctionType() const { return functionType.get(); }
	std::uint32_t           ScriptFunction::GetUserFlags() const { return userFlags; }
	const BSFixedString&    ScriptFunction::GetDocString() const { return docString; }

	void ScriptFunction::InsertLocals(StackFrame* a_frame)
	{
		const auto currentStackPage = a_frame->parent->GetPageForFrame(a_frame);
		const auto localIdxStart = descTable.paramCount;
		for (std::uint32_t i = localIdxStart; i < descTable.totalEntries; i++) {
			auto localType = descTable.entries[i].second;
			a_frame->parent->GetStackFrameVariable(a_frame, i, currentStackPage) = Variable(localType);
		}
	}

	IFunction::CallResult ScriptFunction::Call(const BSTSmartPointer<Stack>& a_stack, [[maybe_unused]] ErrorLogger* a_logger, RE::BSScript::Internal::VirtualMachine* a_vm, bool a_callingFromTasklets)
	{
		if (a_stack == nullptr || a_stack->frames == 0) {
			return CallResult::kFailedAbort;
		}

		if (a_callingFromTasklets) {
			return CallResult::kSetupForVM;
		}

		return reinterpret_cast<VirtualMachine*>(a_vm)->StartScriptExecution(a_stack) ? CallResult::kInProgress : CallResult::kFailedRetry;
	}

	const BSFixedString& ScriptFunction::GetSourceFilename() const { return sourceFileName; }

	bool ScriptFunction::TranslateIPToLineNumber(std::uint32_t a_indexPtr, std::uint32_t& a_lineNumberOut) const
	{
		if (lineNumbers == nullptr || lineNumberCount == 0) {
			a_lineNumberOut = 0;
			return false;
		}

		const auto instructionNumber = instructions.GetInstructionNumberForOffset(a_indexPtr);
		a_lineNumberOut = lineNumbers[std::min(instructionNumber, lineNumberCount - 1)];
		return true;
	}

	bool ScriptFunction::GetVarNameForStackIndex(std::uint32_t a_idx, BSFixedString& a_nameOut) const
	{
		if (a_idx >= descTable.totalEntries) {
			a_nameOut = "";
			return false;
		}

		a_nameOut = descTable.entries[a_idx].first;
		return true;
	}

	bool ScriptFunction::CanBeCalledFromTasklets() const { return true; }
	void ScriptFunction::SetCallableFromTasklets([[maybe_unused]] bool a_callable) {}
}