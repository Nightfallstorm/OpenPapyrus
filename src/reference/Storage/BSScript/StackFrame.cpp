#include "StackFrame.h"

#include "Variable.h"
#include "WritableStringTable.h"
#include "reference/Storage/BSScript/UnlinkedTypes/Function.h"

namespace Source::Storage::BSScript
{
	void StackFrame::RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable, RE::BSScript::ErrorLogger* a_logger)
	{
		auto& stringTable = As<WritableStringTable>(a_stringTable);

		if (owningObjectType) {
			stringTable.RegisterString(owningObjectType->name);
		}

		const auto function = owningFunction.get();
		stringTable.RegisterString(function->GetObjectTypeName());
		stringTable.RegisterString(function->GetName());
		if (!function->GetIsStatic()) {
			stringTable.RegisterString(function->GetStateName());
		}

		RE::BSScript::UnlinkedTypes::Function unlinked;
		if (UnlinkedTypes::Function::Get(&owningFunction, &owningObjectType, a_logger, &unlinked)) {
			As<UnlinkedTypes::Function>(unlinked).RegisterStrings(a_stringTable);
		}

		As<Variable>(self).RegisterStrings(a_stringTable);

		const auto          stack = parent;
		const std::uint32_t pageHint = stack->GetPageForFrame(this);
		for (std::uint32_t i = 0; i < size; ++i) {
			As<Variable>(stack->GetStackFrameVariable(this, i, pageHint)).RegisterStrings(a_stringTable);
		}
	}

	bool StackFrame::Write(const SaveContext& a_context, RE::VMStackID a_stackID, std::uint32_t a_index)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		auto& stringTable = As<WritableStringTable>(*a_context.stringTable);

		const auto function = owningFunction.get();
		const bool isStatic = function->GetIsStatic();
		const auto functionType = function->GetFunctionType();

		std::uint8_t flags = 0;
		if (isStatic) {
			flags |= 1;
		}
		if (instructionsValid) {
			flags |= 2;
		}

		bool ok = a_context.storage->WriteValue(size) == ErrorCode::kSuccess &&
		          a_context.storage->WriteValue(flags) == ErrorCode::kSuccess &&
		          a_context.storage->WriteValue(static_cast<std::uint8_t>(functionType)) == ErrorCode::kSuccess &&
		          stringTable.WriteIndex(a_context.storage, owningObjectType->name) &&
		          stringTable.WriteIndex(a_context.storage, function->GetObjectTypeName()) &&
		          stringTable.WriteIndex(a_context.storage, function->GetName());

		if (ok && !isStatic && functionType == RE::BSScript::IFunction::FunctionType::kNormal) {
			ok = stringTable.WriteIndex(a_context.storage, function->GetStateName());
		}

		if (ok) {
			RE::BSScript::UnlinkedTypes::Function unlinked;
			ok = UnlinkedTypes::Function::Get(&owningFunction, &owningObjectType, a_context.errorLogger, &unlinked) &&
			     a_context.storage->WriteValue<std::uint8_t>(3) == ErrorCode::kSuccess &&  // Opcode version, major
			     a_context.storage->WriteValue<std::uint8_t>(2) == ErrorCode::kSuccess &&  // Opcode version, minor
			     As<UnlinkedTypes::Function>(unlinked).Write(a_context);
		}

		// A script function saves its instruction ordinal, not the bit offset it is stored at
		std::uint32_t instructionPointerOrdinal = instructionPointer;
		if (!function->GetIsNative()) {
			instructionPointerOrdinal = static_cast<RE::BSScript::Internal::ScriptFunction*>(function)->instructions.GetInstructionNumberForOffset(instructionPointer);
		}

		ok = ok &&
		     a_context.storage->WriteValue(instructionPointerOrdinal) == ErrorCode::kSuccess &&
		     As<Variable>(self).Write(a_context);

		const auto          stack = parent;
		const std::uint32_t pageHint = stack->GetPageForFrame(this);
		for (std::uint32_t i = 0; ok && i < size; ++i) {
			ok = As<Variable>(stack->GetStackFrameVariable(this, i, pageHint)).Write(a_context);
		}

		if (!ok) {
			char message[1024];
			std::snprintf(message, sizeof(message), "Failed to write stack frame %u in stack %u to save", a_index, static_cast<std::uint32_t>(a_stackID));
			PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
		}
		return ok;
	}
}
