#include "Function.h"

#include "reference/BSScript/Util.h"
#include "reference/Storage/BSScript/ByteCode/Argument.h"
#include "reference/Storage/BSScript/WritableStringTable.h"

namespace Source::Storage::BSScript::UnlinkedTypes
{
	namespace
	{
		// The name a type is saved under, pooled
		RE::BSFixedString DisplayName(const RE::BSScript::TypeInfo& a_type)
		{
			return RE::BSFixedString(a_type.TypeAsString().c_str());
		}

		// Replaces the local and member variable index operands of a stream with the identifiers they refer to, the inverse of what the linker does
		void ResolveVariableNames(RE::BSScript::UnlinkedTypes::InstructionStream& a_stream, const RE::BSScript::Internal::VDescTable& a_descTable,
			const RE::BSScrapArray<RE::BSFixedString>* a_memberVariableNames, RE::BSScript::ErrorLogger* a_logger, const RE::BSFixedString& a_objectTypeName,
			const RE::BSFixedString& a_functionName)
		{
			using Type = RE::BSScript::ByteCode::Argument::Type;

			for (auto* node = a_stream.instructionListHead; node != nullptr; node = node->next) {
				for (std::uint32_t i = 0; i < node->argCount; ++i) {
					auto& argument = node->args[i];

					if (argument.GetType() == Type::kMemberVarIdx && a_memberVariableNames) {
						const auto index = argument.GetMemberVarIdx();
						bool       resolved = false;

						if (index == 0) {
							argument.SetIdentifier("self");
							resolved = true;
						} else if (index == 1) {
							argument.SetIdentifier("::State");
							resolved = true;
						} else if (index - 2 < a_memberVariableNames->size()) {
							const RE::BSFixedString name = (*a_memberVariableNames)[index - 2];
							if (!name.empty()) {  // The original compares against the interned empty string
								argument.SetIdentifier(name);
								resolved = true;
							}
						}

						if (!resolved) {
							Source::BSScript::FormatAndPostErrorNoStack(a_logger, RE::BSScript::ErrorLogger::Severity::kError, "Failed to find member variable %u used in %s.%s()", index, a_objectTypeName.c_str(), a_functionName.c_str());
						}
					} else if (argument.GetType() == Type::kLocalVarIdx) {
						const auto index = argument.GetLocalVarIdx();
						if (index >= a_descTable.totalEntries) {
							Source::BSScript::FormatAndPostErrorNoStack(a_logger, RE::BSScript::ErrorLogger::Severity::kError, "Failed to find local variable %u used in %s.%s()", index, a_objectTypeName.c_str(), a_functionName.c_str());
						} else {
							argument.SetIdentifier(a_descTable.entries[index].first);
						}
					}
				}
			}
		}
	}

	void Function::Build(RE::BSScript::UnlinkedTypes::Function& a_out, RE::BSTSmartPointer<RE::BSScript::IFunction>* a_function,
		const RE::BSScrapArray<RE::BSFixedString>* a_memberVariableNames, RE::BSScript::ErrorLogger* a_logger)
	{
		a_out = RE::BSScript::UnlinkedTypes::Function{};

		const auto function = a_function->get();
		if (!function) {
			return;
		}

		a_out.returnTypeName = DisplayName(function->GetReturnType());
		a_out.docString = function->GetDocString();
		a_out.isNative = function->GetIsNative();
		a_out.isGlobal = function->GetIsStatic();
		a_out.functionType = function->GetFunctionType();
		a_out.userFlags = function->GetUserFlags();

		a_out.paramNameArray.resize(function->GetParamCount());
		a_out.paramTypeArray.resize(function->GetParamCount());
		for (std::uint32_t i = 0; i < a_out.paramNameArray.size(); ++i) {
			RE::BSFixedString         name("");
			RE::BSScript::TypeInfo    type;
			function->GetParam(i, name, type);

			a_out.paramNameArray[i] = name;
			a_out.paramTypeArray[i] = DisplayName(type);
		}

		if (a_out.isNative) {
			a_out.localNameArray.clear();
			a_out.localTypeArray.clear();
			return;
		}

		// The function's locals and instructions are read from the script function itself
		const auto scriptFunction = static_cast<RE::BSScript::Internal::ScriptFunction*>(function);
		auto&      descTable = scriptFunction->descTable;

		a_out.localNameArray.resize(descTable.totalEntries - descTable.paramCount);
		a_out.localTypeArray.resize(descTable.totalEntries - descTable.paramCount);
		for (std::uint32_t i = 0; i < a_out.localNameArray.size(); ++i) {
			const auto& entry = descTable.entries[descTable.paramCount + i];
			a_out.localNameArray[i] = entry.first;
			a_out.localTypeArray[i] = DisplayName(entry.second);
		}

		// The stream, sized for the function's instructions, filled from the packed ones. Jump targets become relative offsets
		const auto instructionCount = scriptFunction->instructions.GetInstructionNumberForOffset(scriptFunction->instructions.numInstructionBits);

		RE::BSScript::UnlinkedTypes::InstructionStream stream(instructionCount);
		stream.UnpackFrom(scriptFunction->instructions);
		ResolveVariableNames(stream, descTable, a_memberVariableNames, a_logger, function->GetObjectTypeName(), function->GetName());

		a_out.instructionStream = std::move(stream);  // The stream now holds the output's previous, empty, contents
	}

	bool Function::Get(RE::BSTSmartPointer<RE::BSScript::IFunction>* a_function, RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>* a_frameType, RE::BSScript::ErrorLogger* a_logger,
		RE::BSScript::UnlinkedTypes::Function* a_out)
	{
		const auto function = a_function->get();

		// A static function has no object, so no member variables to name
		if (function->GetIsStatic()) {
			Build(*a_out, a_function, nullptr, a_logger);
			return true;
		}

		// The type the function belongs to: the frame's own, or the ancestor that declares it
		RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> current = *a_frameType;
		const RE::BSFixedString                           objectTypeName = function->GetObjectTypeName();
		while (current && current->name.c_str() != objectTypeName.c_str()) {
			current = current->parentTypeInfo;
		}
		if (!current) {
			return false;
		}

		RE::BSScrapArray<RE::BSFixedString> memberVariableNames;
		current->GetMemberVariableNames(memberVariableNames);
		Build(*a_out, a_function, &memberVariableNames, a_logger);
		return true;
	}

	void Function::RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable) const
	{
		auto& stringTable = As<WritableStringTable>(a_stringTable);

		stringTable.RegisterString(returnTypeName);
		stringTable.RegisterString(docString);

		for (std::uint32_t i = 0; i < paramNameArray.size(); ++i) {
			stringTable.RegisterString(paramNameArray[i]);
			stringTable.RegisterString(paramTypeArray[i]);
		}

		if (isNative) {
			return;
		}

		for (std::uint32_t i = 0; i < localNameArray.size(); ++i) {
			stringTable.RegisterString(localNameArray[i]);
			stringTable.RegisterString(localTypeArray[i]);
		}

		// UnlinkedTypes::(anon)::CollectStringsFunctor
		class CollectStringsFunctor : public RE::BSScript::UnlinkedTypes::InstructionStream::InstructionFunctor
		{
		public:
			explicit CollectStringsFunctor(WritableStringTable& a_table) :
				table(a_table) {}

			ForEachResult VisitArgument(RE::BSScript::ByteCode::Argument& a_arg) override
			{
				if (a_arg.IsIdentifier() || a_arg.IsString()) {
					table.RegisterString(a_arg.GetString());
				}
				return ForEachResult::kContinue;
			}

			ForEachResult VisitInstruction([[maybe_unused]] std::uint32_t a_opCode, [[maybe_unused]] std::uint32_t a_info) override { return ForEachResult::kContinue; }

			WritableStringTable& table;
		} functor{ stringTable };

		instructionStream.ForEachInstruction(functor);
	}

	bool Function::Write(const SaveContext& a_context) const
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		auto& stringTable = As<WritableStringTable>(*a_context.stringTable);

		std::uint8_t flags = 0;
		if (isGlobal) {
			flags |= 1;
		}
		if (isNative) {
			flags |= 2;
		}

		// A u16 count, then a (name, type) pair of string indices per entry
		const auto writePairs = [&](const RE::BSScrapArray<RE::BSFixedString>& a_names, const RE::BSScrapArray<RE::BSFixedString>& a_types) {
			if (a_context.storage->WriteValue(static_cast<std::uint16_t>(a_names.size())) != ErrorCode::kSuccess) {
				return false;
			}
			for (std::uint32_t i = 0; i < a_names.size(); ++i) {
				if (!stringTable.WriteIndex(a_context.storage, a_names[i]) || !stringTable.WriteIndex(a_context.storage, a_types[i])) {
					return false;
				}
			}
			return true;
		};

		const bool ok = stringTable.WriteIndex(a_context.storage, returnTypeName) &&
		                stringTable.WriteIndex(a_context.storage, docString) &&
		                a_context.storage->WriteValue(userFlags) == ErrorCode::kSuccess &&
		                a_context.storage->WriteValue(flags) == ErrorCode::kSuccess &&
		                writePairs(paramNameArray, paramTypeArray);
		if (!ok) {
			return false;
		}

		if (isNative) {
			return a_context.storage->WriteValue<std::uint16_t>(0) == ErrorCode::kSuccess &&  // Locals
			       a_context.storage->WriteValue<std::uint16_t>(0) == ErrorCode::kSuccess;    // Opcodes
		}

		if (!writePairs(localNameArray, localTypeArray) ||
			a_context.storage->WriteValue(static_cast<std::uint16_t>(instructionStream.functionCodeSize)) != ErrorCode::kSuccess) {
			return false;
		}

		// UnlinkedTypes::(anon)::WriteInstructionsFunctor
		class WriteInstructionsFunctor : public RE::BSScript::UnlinkedTypes::InstructionStream::InstructionFunctor
		{
		public:
			explicit WriteInstructionsFunctor(const SaveContext& a_ctx) :
				context(a_ctx) {}

			ForEachResult VisitArgument(RE::BSScript::ByteCode::Argument& a_arg) override
			{
				ok = ok && As<ByteCode::Argument>(a_arg).Write(context);

				if (ok) {
					using OpCode = RE::BSScript::Internal::CodeTasklet::OpCode;

					// `info` is the total argument count, so the number of variable arguments is what remains after the fixed operands
					std::uint32_t fixedCount = 0;
					if (opCode == std::to_underlying(OpCode::kCALLMETHOD) || opCode == std::to_underlying(OpCode::kCALLSTATIC)) {
						fixedCount = 3;
					} else if (opCode == std::to_underlying(OpCode::kCALLPARENT)) {
						fixedCount = 2;
					}

					// After the last fixed operand an extra argument is written: how many variable arguments follow
					if (fixedCount != 0 && argIndex == fixedCount - 1) {
						RE::BSScript::ByteCode::Argument varArgCount;
						varArgCount.SetInt(static_cast<std::int32_t>(info - fixedCount));
						ok = As<ByteCode::Argument>(varArgCount).Write(context);
					}
				}

				++argIndex;
				return ok ? ForEachResult::kContinue : ForEachResult::kStop;
			}

			ForEachResult VisitInstruction(std::uint32_t a_opCode, std::uint32_t a_info) override
			{
				opCode = a_opCode;
				argIndex = 0;
				info = a_info;
				ok = ok && context.storage->WriteValue(static_cast<std::uint8_t>(a_opCode)) == RE::BSStorageDefs::ErrorCode::kSuccess;
				return ok ? ForEachResult::kContinue : ForEachResult::kStop;
			}

			const SaveContext& context;
			std::uint32_t      opCode{ 0 };
			std::uint32_t      argIndex{ 0 };
			std::uint32_t      info{ 0 };
			bool               ok{ true };
		} functor{ a_context };

		instructionStream.ForEachInstruction(functor);
		return functor.ok;
	}
}
