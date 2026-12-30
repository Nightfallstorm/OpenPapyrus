#include "StackFrame.h"

#include "ReadableStringTable.h"
#include "Variable.h"
#include "WritableStringTable.h"
#include "reference/BSScript/LinkerProcessor.h"
#include "reference/Storage/BSScript/UnlinkedTypes/Function.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Internal/VirtualMachine.h"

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

	namespace
	{
		// Resolves the type names of a saved function through the VM instead of the linker
		class VMTypeResolveFunctor final : public RE::BSScript::UnlinkedTypes::ConvertTypeFunctor
		{
		public:
			explicit VMTypeResolveFunctor(Source::BSScript::Internal::VirtualMachine* a_vm) :
				vm(a_vm) {}

			bool ConvertVariableType(RE::BSFixedString* a_typeAsString, RE::BSScript::TypeInfo& a_typeOut) override
			{
				using RawType = RE::BSScript::TypeInfo::RawType;

				static const RE::BSFixedString kNone("NONE");
				static const RE::BSFixedString kString("STRING");
				static const RE::BSFixedString kInt("INT");
				static const RE::BSFixedString kFloat("FLOAT");
				static const RE::BSFixedString kBool("BOOL");

				RE::BSFixedString baseName = *a_typeAsString;
				bool              isArray = false;
				const std::string_view text(a_typeAsString->c_str(), a_typeAsString->length());
				if (text.ends_with("[]")) {
					isArray = true;
					baseName = RE::BSFixedString(std::string(text.substr(0, text.size() - 2)).c_str());
				}

				if (baseName == kNone) {
					a_typeOut = RE::BSScript::TypeInfo();  // The array flag is ignored for NONE
					return true;
				}
				if (baseName == kString) {
					a_typeOut = RE::BSScript::TypeInfo(isArray ? RawType::kStringArray : RawType::kString);
					return true;
				}
				if (baseName == kInt) {
					a_typeOut = RE::BSScript::TypeInfo(isArray ? RawType::kIntArray : RawType::kInt);
					return true;
				}
				if (baseName == kFloat) {
					a_typeOut = RE::BSScript::TypeInfo(isArray ? RawType::kFloatArray : RawType::kFloat);
					return true;
				}
				if (baseName == kBool) {
					a_typeOut = RE::BSScript::TypeInfo(isArray ? RawType::kBoolArray : RawType::kBool);
					return true;
				}

				RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> typeInfo;
				if (!vm->GetScriptObjectType1(baseName, typeInfo) || !typeInfo) {
					a_typeOut = RE::BSScript::TypeInfo();
					return false;
				}

				auto raw = static_cast<std::uintptr_t>(typeInfo->GetRawType());  // The type ID of a class is its pointer
				if (isArray) {
					raw |= 1;
				}
				a_typeOut = RE::BSScript::TypeInfo(static_cast<RawType>(raw));
				return true;  // The VM's type map keeps the type alive after the local reference is dropped
			}

			Source::BSScript::Internal::VirtualMachine* vm;
		};

		// The checksum of the packed instruction data (rounded up to whole 32 bit words), 0 for an empty stream
		std::uint32_t GetInstructionStreamChecksum(const RE::BSScript::ByteCode::PackedInstructionStream& a_stream)
		{
			if (!a_stream.instructions || a_stream.numInstructionBits == 0) {
				return 0;
			}
			const std::size_t byteCount = ((a_stream.numInstructionBits + 0x1F) >> 3) & 0x1FFFFFFC;
			return RE::detail::GenerateCRC32({ static_cast<const std::uint8_t*>(a_stream.instructions), byteCount });
		}

		// Whether the game's and the saved function are the same: signature, local variables and instruction count (not the opcodes)
		bool FunctionsMatch(const RE::BSTSmartPointer<RE::BSScript::IFunction>& a_lhs, const RE::BSTSmartPointer<RE::BSScript::IFunction>& a_rhs)
		{
			auto* lhs = a_lhs.get();
			auto* rhs = a_rhs.get();
			if (!lhs || !rhs) {
				return !lhs && !rhs;
			}

			if (rhs->GetReturnType() != lhs->GetReturnType() ||
				lhs->GetParamCount() != rhs->GetParamCount() ||
				lhs->GetIsNative() != rhs->GetIsNative() ||
				lhs->GetIsStatic() != rhs->GetIsStatic()) {
				return false;
			}

			for (std::uint32_t i = 0; i < lhs->GetParamCount(); ++i) {
				RE::BSFixedString      lhsName("");
				RE::BSFixedString      rhsName("");
				RE::BSScript::TypeInfo lhsType;
				RE::BSScript::TypeInfo rhsType;
				lhs->GetParam(i, lhsName, lhsType);
				rhs->GetParam(i, rhsName, rhsType);
				if (!(lhsName == rhsName) || rhsType != lhsType) {
					return false;
				}
			}

			if (lhs->GetIsNative()) {
				return true;
			}

			// Both are script functions: the original reads their descriptor tables and instruction streams directly
			auto* lhsScript = static_cast<RE::BSScript::Internal::ScriptFunction*>(lhs);
			auto* rhsScript = static_cast<RE::BSScript::Internal::ScriptFunction*>(rhs);

			const std::uint32_t localCount = lhsScript->descTable.totalEntries - lhsScript->descTable.paramCount;
			if (localCount != static_cast<std::uint32_t>(rhsScript->descTable.totalEntries - rhsScript->descTable.paramCount)) {
				return false;
			}

			// An index past the table reads an empty entry
			using DescEntry = RE::BSTTuple<RE::BSFixedString, RE::BSScript::TypeInfo>;
			static const DescEntry emptyEntry{ RE::BSFixedString(""), RE::BSScript::TypeInfo() };
			const auto             entryAt = [](const RE::BSScript::Internal::VDescTable& a_table, std::uint32_t a_index) -> const DescEntry& {
				return a_index >= a_table.totalEntries ? emptyEntry : a_table.entries[a_index];
			};

			for (std::uint32_t i = 0; i < localCount; ++i) {
				const auto& lhsEntry = entryAt(lhsScript->descTable, lhsScript->descTable.paramCount + i);
				const auto& rhsEntry = entryAt(rhsScript->descTable, rhsScript->descTable.paramCount + i);
				if (!(lhsEntry.first == rhsEntry.first) || lhsEntry.second != rhsEntry.second) {
					return false;
				}
			}

			return GetInstructionStreamChecksum(rhsScript->instructions) == GetInstructionStreamChecksum(lhsScript->instructions);
		}
	}

	bool StackFrame::Read(const LoadContext& a_context, std::uint32_t a_index, bool* a_frameOk)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;
		using Severity = RE::BSScript::ErrorLogger::Severity;

		const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

		auto&      strings = As<ReadableStringTable>(*a_context.stringTable);
		const auto stackID = static_cast<std::uint32_t>(parent->stackID);

		instructionsValid = true;  // The saved flag is read but ignored

		std::uint8_t flags = 0;
		bool         ok = a_context.storage->ReadValue(flags) == ErrorCode::kSuccess;
		bool         frameOk = true;  // Also the object flag of every variable read

		std::uint8_t functionType = 0;
		{
			std::uint8_t savedType = 0;
			ok = ok && a_context.storage->ReadValue(savedType) == ErrorCode::kSuccess;
			if (ok) {
				if (savedType < 3) {
					functionType = savedType;
				} else {
					PostLoadMessageF(a_context, Severity::kWarning, "Function type is out of range. Stack frame %u in stack %u will not be resumed", a_index, stackID);
					frameOk = false;
				}
			}
		}

		RE::BSFixedString typeName("");
		ok = ok && strings.ReadString(a_context.storage, typeName);
		// An assignment in the original: it overwrites the flag, an earlier failure is lost
		frameOk = a_context.vm->GetScriptObjectType1(typeName, owningObjectType) && owningObjectType != nullptr;

		RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> functionObjectType;
		ok = ok && strings.ReadString(a_context.storage, typeName);  // The same string again: the object type of the function itself
		frameOk = a_context.vm->GetScriptObjectType1(typeName, functionObjectType) && functionObjectType && frameOk;

		RE::BSTSmartPointer<RE::BSScript::IFunction> gameFunction;
		RE::BSFixedString                            functionName("");
		const RE::BSFixedString                      emptyStateName("");
		RE::BSFixedString                            stateName = emptyStateName;
		ok = ok && strings.ReadString(a_context.storage, functionName);

		if (functionType != 0) {
			if (ok && functionObjectType && functionObjectType->HasProperty(functionName, true)) {
				if (auto* property = functionObjectType->GetProperty(functionName, true)) {
					if (functionType != 1) {
						property->GetSetFunction(gameFunction);
					} else {
						property->GetGetFunction(gameFunction);
					}
				}
			}
		} else if ((flags & 1) == 0) {
			ok = ok && strings.ReadString(a_context.storage, stateName);
			if (ok && functionObjectType) {
				functionObjectType->LookupDeclaredMemberFunction(stateName, functionName, gameFunction, true);
			}
		} else if (ok) {
			if (functionObjectType) {
				functionObjectType->LookupDeclaredStaticFunction(functionName, gameFunction, true);
			}
		}

		// The function as it was saved, made into one that can run
		RE::BSTSmartPointer<RE::BSScript::IFunction> savedFunction;
		if (ok) {
			std::uint8_t majorVersion = 0;
			std::uint8_t minorVersion = 0;
			const bool   versionsOk = a_context.storage->ReadValue(majorVersion) == ErrorCode::kSuccess && a_context.storage->ReadValue(minorVersion) == ErrorCode::kSuccess;

			static const RE::BSFixedString        sourceFileName("<savegame>");
			RE::BSScript::UnlinkedTypes::Function unlinked;

			if (!versionsOk || !As<UnlinkedTypes::Function>(unlinked).Read(a_context, false, sourceFileName.c_str())) {
				ok = false;
			} else {
				VMTypeResolveFunctor functor{ a_context.vm };

				if (!unlinked.isGlobal) {
					if (functionObjectType) {
						if (functionObjectType->linkedValid != RE::BSScript::ObjectTypeInfo::LinkValidState::kLinkedValid) {
							frameOk = false;
							PostLoadMessageF(a_context, Severity::kWarning, "Object %s is flagged as invalid. Stack frame %u in stack %u will not be resumed", typeName.c_str(), a_index, stackID);
						} else {
							RE::BSTScrapHashMap<RE::BSFixedString, std::uint32_t> slotMap;
							Source::BSScript::LinkerProcessor::PopulateVariableSlotMap(functionObjectType, slotMap, true);
							frameOk = Source::BSScript::LinkerProcessor::ConvertFunction(&unlinked, sourceFileName, typeName, stateName, functionName, &slotMap, &functor, nullptr, a_context.errorLogger, savedFunction);
						}
					}
				} else {
					frameOk = Source::BSScript::LinkerProcessor::ConvertFunction(&unlinked, sourceFileName, typeName, stateName, functionName, nullptr, &functor, nullptr, a_context.errorLogger, savedFunction);
				}
			}
		}

		if (!gameFunction) {
			if (!savedFunction) {
				owningFunction = nullptr;
			} else {
				PostLoadMessageF(a_context, Severity::kWarning, "Function %s.%s.%s in stack frame %u in stack %u doesn't exist in the in-game resource files - using version from save",
					typeName.c_str(), stateName.c_str(), functionName.c_str(), a_index, stackID);
				owningFunction = savedFunction;
			}
		} else if (savedFunction) {
			if (FunctionsMatch(gameFunction, savedFunction)) {
				owningFunction = gameFunction;
			} else {
				const bool gameNative = gameFunction->GetIsNative();
				const bool savedNative = !gameNative && savedFunction->GetIsNative();
				if (gameNative || !savedNative) {
					PostLoadMessageF(a_context, Severity::kWarning, "Function %s.%s.%s in stack frame %u in stack %u differs from the in-game resource files - using version from save",
						typeName.c_str(), stateName.c_str(), functionName.c_str(), a_index, stackID);
					owningFunction = savedFunction;
				} else {
					PostLoadMessageF(a_context, Severity::kError, "Function %s.%s.%s in stack frame %u in stack %u is native in the save, but non-native in game. Cannot restore function.",
						typeName.c_str(), stateName.c_str(), functionName.c_str(), a_index, stackID);
					instructionsValid = false;
					owningFunction = nullptr;
				}
			}
		} else {
			owningFunction = gameFunction;
		}

		bool frameRead = false;
		if (ok && a_context.storage->ReadValue(instructionPointer) == ErrorCode::kSuccess) {
			if (auto* function = owningFunction.get(); function && !function->GetIsNative()) {
				// The save holds the number of the instruction, the frame the bit offset it is stored at
				instructionPointer = static_cast<RE::BSScript::Internal::ScriptFunction*>(function)->instructions.GetBitOffsetForInstructionNumber(instructionPointer);
			}
			frameRead = As<Variable>(self).Read(a_context, &frameOk);
		}

		const std::uint32_t pageHint = parent->GetPageForFrame(this);

		bool sizeOk = true;
		if (frameRead) {
			if (auto* function = owningFunction.get()) {
				sizeOk = size == function->GetStackFrameSize();
				if (sizeOk) {
					RE::BSFixedString      paramName("");
					RE::BSScript::TypeInfo paramType;
					const auto             paramCount = function->GetParamCount();
					for (std::uint32_t i = 0; i < paramCount; ++i) {
						function->GetParam(i, paramName, paramType);
						parent->GetStackFrameVariable(this, i, pageHint) = RE::BSScript::Variable(paramType);  // The parameters start as their type's default
					}
					function->InsertLocals(this);
				}
			}
		}

		for (std::uint32_t i = 0; i < size && frameRead; ++i) {
			RE::BSScript::Variable loaded;
			frameRead = As<Variable>(loaded).Read(a_context, &frameOk);
			if (frameRead && sizeOk) {
				auto& slot = parent->GetStackFrameVariable(this, i, pageHint);
				sizeOk = loaded.GetType() == slot.GetType();
				if (!sizeOk) {
					PostLoadMessageF(a_context, Severity::kWarning, "Variable %u in stack frame %u in stack %u loaded from save doesn't match compiled type - this function will be prevented from running", i, a_index, stackID);
				} else {
					slot = loaded;
				}
			}
		}

		if (!frameRead || !frameOk) {
			PostLoadMessageF(a_context, Severity::kError, "Failed to read stack frame %u in stack %u from save", a_index, stackID);
		}

		if (!instructionsValid || !sizeOk) {
			char stateText[0x400];
			std::snprintf(stateText, sizeof(stateText), "the empty state");
			if (!(stateName == emptyStateName)) {
				std::snprintf(stateText, sizeof(stateText), "the \"%s\" state", stateName.c_str());
			}
			PostLoadMessageF(a_context, Severity::kWarning, "Function %s.%s in %s differs since this save game was made - function will not be resumed", typeName.c_str(), functionName.c_str(), stateText);
		}

		if (!*a_frameOk || !frameOk || !sizeOk || !instructionsValid) {
			*a_frameOk = false;
		} else {
			*a_frameOk = true;
			if (frameRead) {
				a_context.vm->GetSavePatcherInterface()->PatchStackFrame(this, a_context.vanillaVM);
			}
		}
		return frameRead;
	}
}
