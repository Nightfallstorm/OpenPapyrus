#include "Function.h"

#include "reference/BSScript/Util.h"
#include "reference/Storage/BSScript/ByteCode/Argument.h"
#include "reference/Storage/BSScript/ReadableStringTable.h"
#include "reference/Storage/BSScript/WritableStringTable.h"
#include "reference/TLSTaskFlagGuard.h"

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

	namespace
	{
		// The instructions the unlinked streams hold, in opcode order: the name and the kind of each operand
		//   S identifier, I int or identifier, F float or identifier, A any, L label, N type, property or function name, Q string or identifier, u unsigned int, * the variable arguments (a count and then that many)
		// DIVERGENCE: the original keeps these in the game's data with the file version each opcode appeared in, and rejects an opcode newer than the file. Not read from there
		// (the address is SE 1.5.97 only), so that check is not made
		struct OpcodeDefinition
		{
			const char* name;
			const char* operands;
		};

		constexpr std::array<OpcodeDefinition, 0x24> kOpcodeDefinitions{ {
			{ "nop", "" },
			{ "iadd", "SII" },
			{ "fadd", "SFF" },
			{ "isub", "SII" },
			{ "fsub", "SFF" },
			{ "imul", "SII" },
			{ "fmul", "SFF" },
			{ "idiv", "SII" },
			{ "fdiv", "SFF" },
			{ "imod", "SII" },
			{ "not", "SA" },
			{ "ineg", "SI" },
			{ "fneg", "SF" },
			{ "assign", "SA" },
			{ "cast", "SA" },
			{ "cmp_eq", "SAA" },
			{ "cmp_lt", "SAA" },
			{ "cmp_le", "SAA" },
			{ "cmp_gt", "SAA" },
			{ "cmp_ge", "SAA" },
			{ "jmp", "L" },
			{ "jmpt", "AL" },
			{ "jmpf", "AL" },
			{ "callmethod", "NSS*" },
			{ "callparent", "NS*" },
			{ "callstatic", "NNS*" },
			{ "return", "A" },
			{ "strcat", "SQQ" },
			{ "propget", "NSS" },
			{ "propset", "NSA" },
			{ "array_create", "Su" },
			{ "array_length", "SS" },
			{ "array_getelement", "SSI" },
			{ "array_setelement", "SIA" },
			{ "array_findelement", "SSAI" },
			{ "array_rfindelement", "SSAI" },
		} };

		// The instruction being read. It adds its arguments to the stream as they are read, and takes them back when it turns out to be broken
		struct PendingInstruction
		{
			RE::BSScript::UnlinkedTypes::InstructionStream*                    stream{ nullptr };
			std::uint32_t                                                      opcode{ 0 };
			std::uint32_t                                                      argCount{ 0 };
			RE::BSScript::UnlinkedTypes::InstructionStream::InstructionRecord* recordSlot{ nullptr };
			bool                                                               valid{ true };

			void AddArgument(const RE::BSScript::ByteCode::Argument& a_argument)
			{
				stream->AddArgument(a_argument);
				++argCount;
			}

			// Takes back the arguments this instruction added to the stream, which are always the last ones of the node list
			void DiscardArguments()
			{
				auto* node = stream->tailNode;
				if (!node) {
					return;
				}

				stream->argumentCount -= argCount;

				RE::BSScript::UnlinkedTypes::InstructionNode* emptied = nullptr;  // A node that gave all its arguments back, unlinked at the start of the next round
				while (argCount != 0) {
					if (emptied) {
						node = emptied->prev;
						node->next = nullptr;
						stream->tailNextLink = &node->next;
						stream->threadScrapHeap->Deallocate(emptied);
						stream->tailNode = node;
						emptied = nullptr;
					}

					const std::uint32_t nodeCount = node->argCount;
					std::uint32_t       take = argCount;
					if (take >= nodeCount) {
						emptied = node;
						take = nodeCount;
					}
					node->argCount = nodeCount - take;
					argCount -= take;

					for (std::uint32_t i = 0; i < take; ++i) {
						node->args[nodeCount - 1 - i].~Argument();
					}
				}
			}

			// Drops the arguments of a broken instruction and writes the record
			void Finish()
			{
				if (!valid) {
					opcode = 0;
					DiscardArguments();
				}

				recordSlot->opcode = opcode;
				recordSlot->info = static_cast<std::uint16_t>(argCount);  // The low 16 bits are the argument count
			}
		};

		// The identifier an argument holds, the empty string for any other argument
		RE::BSFixedString GetIdentifierName(const RE::BSScript::ByteCode::Argument& a_argument)
		{
			return a_argument.GetType() == RE::BSScript::ByteCode::Argument::Type::kIdentifier ? a_argument.GetString() : RE::BSFixedString("");
		}

		// Reads the opcodes and their arguments (mirror of the writer in `Function::Write`) into a stream sized for `functionCodeSize` instructions
		bool ReadInstructions(const LoadContext& a_context, RE::BSScript::UnlinkedTypes::InstructionStream& a_stream, const char* a_relPath)
		{
			using ErrorCode = RE::BSStorageDefs::ErrorCode;
			using Severity = RE::BSScript::ErrorLogger::Severity;
			using ArgType = RE::BSScript::ByteCode::Argument::Type;

			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk17);

			const auto post = [&](Severity a_severity, const char* a_format, auto... a_args) {
				char message[0x400];
				std::snprintf(message, sizeof(message), a_format, a_args...);
				Source::BSScript::FormatAndPostErrorNoStack(a_context.errorLogger, a_severity, "%s : %s", a_relPath, message);
			};

			bool ok = true;
			for (std::uint32_t index = 0; index < a_stream.functionCodeSize && ok; ++index) {
				std::uint8_t opcode = 0;
				if (a_context.storage->ReadValue(opcode) != ErrorCode::kSuccess) {
					Source::BSScript::FormatAndPostErrorNoStack(a_context.errorLogger, Severity::kFatal, "%s : %s", a_relPath, "Error reading instruction opcode from store.");
					ok = false;
					break;
				}
				if (opcode >= kOpcodeDefinitions.size()) {
					post(Severity::kError, "Unknown opcode: 0x%Xh", static_cast<unsigned>(opcode));
					ok = false;
					break;
				}

				const auto& definition = kOpcodeDefinitions[opcode];
				const auto  operandCount = static_cast<std::uint32_t>(std::strlen(definition.operands));

				PendingInstruction pending{};
				pending.stream = &a_stream;
				pending.opcode = opcode;
				pending.recordSlot = a_stream.recordWriteCursor;
				pending.valid = true;
				++a_stream.recordWriteCursor;  // One 0xC byte record

				std::uint32_t slot = 0;
				std::int32_t  variableArgsLeft = 0;  // The arguments of the current '*' operand that are still to come
				while (slot < operandCount) {
					RE::BSScript::ByteCode::Argument argument;
					if (!As<ByteCode::Argument>(argument).Read(a_context)) {
						post(Severity::kError, "Failed to read argument %u on instruction %u (%s)", slot, index, definition.name);
						pending.valid = false;
						ok = false;
					}

					if (ok) {
						bool        argumentOk = true;
						bool        isCount = false;   // This argument only announces the variable ones
						bool        reported = false;  // The error was already posted
						const char* expected = "";

						const auto type = argument.GetType();
						switch (definition.operands[slot]) {
						case '*':
							if (variableArgsLeft == 0) {
								isCount = true;
								std::int32_t count = 0;
								if (type == ArgType::kInt) {
									count = argument.GetInt();
								}
								if (type != ArgType::kInt || count < 0) {
									argumentOk = false;
									expected = "an BSUInt32 count for variable length arguments";
								} else {
									variableArgsLeft = count;
									if (static_cast<std::uint32_t>(count) >= 0x200) {
										post(Severity::kError, "Function call has %u parameters, and we only support up to %d", static_cast<unsigned>(count), 0x1ff);
										pending.valid = false;
										ok = false;
										reported = true;
									}
								}
							} else {
								--variableArgsLeft;
							}
							break;
						case 'F':
							if (type != ArgType::kIdentifier && type != ArgType::kFloat) {
								argumentOk = false;
								expected = "a float literal or an identifier";
							}
							break;
						case 'I':
							if (type != ArgType::kIdentifier && type != ArgType::kInt) {
								argumentOk = false;
								expected = "an integer literal or an identifier";
							}
							break;
						case 'L':
							if (type != ArgType::kInt) {
								argumentOk = false;
								expected = "a label";
							}
							break;
						case 'N':
							if (type == ArgType::kIdentifier) {
								argument.SetString(GetIdentifierName(argument));  // The identifier becomes a string argument holding its name
							} else if (type != ArgType::kString) {
								argumentOk = false;
								expected = "a type, property, or function name";
							}
							break;
						case 'Q':
							if (type != ArgType::kIdentifier && type != ArgType::kString) {
								argumentOk = false;
								expected = "a string literal or an identifier";
							}
							break;
						case 'S':
							if (type != ArgType::kIdentifier) {
								argumentOk = false;
								expected = "an identifier";
							}
							break;
						case 'u':
							if (type != ArgType::kInt || argument.GetInt() < 0) {
								argumentOk = false;
								expected = "an unsigned integer literal";
							}
							break;
						default:
							break;  // Any argument
						}

						if (!argumentOk) {
							post(Severity::kError, "Argument %u on instruction %s must be %s", slot, definition.name, expected);
							pending.valid = false;
							ok = false;
						} else if (!reported && !isCount) {
							pending.AddArgument(argument);
						}
					}

					if (variableArgsLeft == 0) {
						++slot;
					}
					if (!ok) {
						break;
					}
				}

				pending.Finish();
			}
			return ok;
		}
	}

	bool Function::Read(const LoadContext& a_context, bool a_readDocString, const char* a_relPath)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;
		using Severity = RE::BSScript::ErrorLogger::Severity;

		auto& strings = As<ReadableStringTable>(*a_context.stringTable);

		bool       ok = true;
		const auto fail = [&](const char* a_message) {
			Source::BSScript::FormatAndPostErrorNoStack(a_context.errorLogger, Severity::kError, "%s : %s", a_relPath, a_message);
			ok = false;
		};

		RE::BSFixedString returnType("");
		if (strings.ReadString(a_context.storage, returnType)) {
			returnTypeName = returnType;
		} else {
			fail("Error reading function return type from store.");
		}

		if (ok) {
			RE::BSFixedString doc;  // Starts without data, not as '', and is assigned as such when the doc string is skipped
			const bool        docOk = a_readDocString ? strings.ReadString(a_context.storage, doc) : strings.SkipString(a_context.storage);
			if (docOk) {
				docString = doc;
			} else {
				fail("Error reading function docstring from store.");
			}
		}

		std::uint32_t savedUserFlags = 0;  // Only assigned by a successful read
		if (ok && a_context.storage->ReadValue(savedUserFlags) != ErrorCode::kSuccess) {
			fail("Error reading function user-flags from store.");
		}
		userFlags = savedUserFlags;

		std::uint8_t flags = 0;
		if (ok && a_context.storage->ReadValue(flags) != ErrorCode::kSuccess) {
			fail("Error reading function flags from store.");
		}
		isNative = (flags >> 1) & 1;  // Stored after a failed read as well
		isGlobal = flags & 1;

		std::uint16_t paramCount = 0;
		if (ok && a_context.storage->ReadValue(paramCount) != ErrorCode::kSuccess) {
			fail("Error reading function param count from store.");
		}

		{
			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk17);
			paramNameArray.resize(paramCount);
			paramTypeArray.resize(paramCount);
		}

		for (std::uint16_t i = 0; ok && i < paramCount; ++i) {
			RE::BSFixedString name("");
			RE::BSFixedString type("");
			if (!strings.ReadString(a_context.storage, name)) {
				fail("Error reading function parameter name from store.");
			} else if (strings.ReadString(a_context.storage, type)) {
				const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk17);
				paramNameArray[i] = name;
				paramTypeArray[i] = type;
			} else {
				fail("Error reading function parameter type from store.");
			}
		}

		std::uint16_t localCount = 0;
		if (ok && a_context.storage->ReadValue(localCount) != ErrorCode::kSuccess) {
			fail("Error reading function locals count from store.");
			return false;  // Before the local arrays are sized
		}

		{
			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk17);
			localNameArray.resize(localCount);
			localTypeArray.resize(localCount);
		}

		for (std::uint16_t i = 0; ok && i < localCount; ++i) {
			RE::BSFixedString name("");
			RE::BSFixedString type("");
			if (!strings.ReadString(a_context.storage, name)) {
				fail("Error reading function local name from store.");
			} else if (strings.ReadString(a_context.storage, type)) {
				const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk17);
				localNameArray[i] = name;
				localTypeArray[i] = type;
			} else {
				fail("Error reading function type name from store.");  // Sic: the message of the locals' type
			}
		}

		if (ok) {
			std::uint16_t codeSize = 0;
			if (a_context.storage->ReadValue(codeSize) != ErrorCode::kSuccess) {
				fail("Error reading function code size from store.");
			} else if (codeSize != 0) {
				RE::BSScript::UnlinkedTypes::InstructionStream stream(codeSize);
				ok = ReadInstructions(a_context, stream, a_relPath);
				if (ok) {
					instructionStream = std::move(stream);  // `stream` now holds the previous, empty, stream
				}
			}
		}
		return ok;
	}
}
