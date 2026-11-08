#include "NativeFunctionStub.h"

#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Util.h"

namespace
{
	const RE::BSFixedString NATIVE = "native";
}

namespace Source::BSScript::Internal
{
	NativeFunctionStub::NativeFunctionStub(NativeFunctionStubData& data) :
		name(data.name), typeName(data.typeName), stateName(data.stateName), retType(data.retType), descTable(std::move(data.descTable)), isGlobal(data.isGlobal),
		isCallableFromTasklets(false), userFlags(data.userFlags), docString(data.docString) {}

	NativeFunctionStub::~NativeFunctionStub() = default; // 00

	// add
	const BSFixedString& NativeFunctionStub::GetName() const { return name; }
	const BSFixedString& NativeFunctionStub::GetObjectTypeName() const { return typeName; }
	const BSFixedString& NativeFunctionStub::GetStateName() const { return stateName; }
	TypeInfo             NativeFunctionStub::GetReturnType() const { return retType; }
	std::uint32_t        NativeFunctionStub::GetParamCount() const { return descTable.paramCount; }

	void NativeFunctionStub::GetParam(std::uint32_t a_idx, BSFixedString& a_nameOut, TypeInfo& a_typeOut) const
	{
		if (a_idx >= descTable.paramCount) {
			a_nameOut = "";
			a_typeOut = TypeInfo();
		} else {
			a_nameOut = descTable.entries[a_idx].first;
			a_typeOut = descTable.entries[a_idx].second;
		}
	}

	std::uint32_t           NativeFunctionStub::GetStackFrameSize() const { return descTable.paramCount; }
	bool                    NativeFunctionStub::GetIsNative() const { return true; }
	bool                    NativeFunctionStub::GetIsStatic() const { return isGlobal; }
	bool                    NativeFunctionStub::GetIsEmpty() const { return false; }
	IFunction::FunctionType NativeFunctionStub::GetFunctionType() const { return FunctionType::kNormal; }
	std::uint32_t           NativeFunctionStub::GetUserFlags() const { return userFlags; }
	const BSFixedString&    NativeFunctionStub::GetDocString() const { return docString; }
	void                    NativeFunctionStub::InsertLocals([[maybe_unused]] StackFrame* a_frame) {}

	IFunction::
	CallResult NativeFunctionStub::Call(const BSTSmartPointer<Stack>& a_stack, ErrorLogger* a_logger, [[maybe_unused]] RE::BSScript::Internal::VirtualMachine* a_vm, [[maybe_unused]] bool a_callingFromTasklets)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk14);
		FormatAndPostError(a_logger, a_stack, ErrorLogger::Severity::kError, R"(error: Unbound native function "%s" called)", name.c_str());
		a_stack->returnValue = Variable();
		return CallResult::kCompleted;
	}

	const BSFixedString& NativeFunctionStub::GetSourceFilename() const { return NATIVE; }

	bool NativeFunctionStub::TranslateIPToLineNumber([[maybe_unused]] std::uint32_t a_indexPtr, std::uint32_t& a_lineNumberOut) const
	{
		a_lineNumberOut = 0;
		return false;
	}

	bool NativeFunctionStub::GetVarNameForStackIndex(std::uint32_t a_idx, BSFixedString& a_nameOut) const
	{
		if (a_idx >= descTable.totalEntries) {
			a_nameOut = "";
			return false;
		}

		a_nameOut = descTable.entries[a_idx].first;
		return true;
	}

	bool NativeFunctionStub::CanBeCalledFromTasklets() const { return isCallableFromTasklets; }

	void NativeFunctionStub::SetCallableFromTasklets(bool a_callable)
	{
		isCallableFromTasklets = a_callable;
	}
}