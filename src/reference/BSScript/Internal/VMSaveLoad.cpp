#include "VirtualMachine.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Util.h"
#include "RawFuncCallQuery.h"

// TODO: Sort functions and continue moving statics into appropriate places

#undef GetObject

namespace
{
	// TODO: De-duplicate
	// Same locking as the message queues' own Push/Pop: CAS 0 -> 1 to acquire, 1 -> 0 to release
	class MessageQueueLockGuard
	{
	public:
		explicit MessageQueueLockGuard(volatile std::uint32_t& a_lock) :
			lock(reinterpret_cast<volatile long*>(&a_lock))
		{
			while (_InterlockedCompareExchange(lock, 1, 0) != 0) {
				_mm_pause();
			}
		}

		~MessageQueueLockGuard() { _InterlockedCompareExchange(lock, 0, 1); }

		MessageQueueLockGuard(const MessageQueueLockGuard&) = delete;

		MessageQueueLockGuard& operator=(const MessageQueueLockGuard&) = delete;

	private:
		volatile long* lock;
	};
}


namespace Source::BSScript::Internal
{
	namespace
	{
		// BSScript::(anonymous namespace)::VMTypeResolveFunctor : UnlinkedTypes::Function::ConvertTypeFunctor - resolves type names through the VM instead of the linker
		class VMTypeResolveFunctor final : public UnlinkedTypes::ConvertTypeFunctor
		{
		public:
			explicit VMTypeResolveFunctor(IVirtualMachine* a_vm) :
				vm(a_vm) {}

			~VMTypeResolveFunctor() override = default; // 00

			bool ConvertVariableType(BSFixedString* a_typeAsString, TypeInfo& a_typeOut) override // 01 - sub_141246c10
			{
				using RawType = TypeInfo::RawType;

				static const BSFixedString kNone("NONE");
				static const BSFixedString kString("STRING");
				static const BSFixedString kInt("INT");
				static const BSFixedString kFloat("FLOAT");
				static const BSFixedString kBool("BOOL");

				BSFixedString baseName = *a_typeAsString;
				bool isArray = false; // StripArraySuffix(*a_typeAsString, baseName);
				if (std::string_view(*a_typeAsString).ends_with("[]")) {
					isArray = true;
					baseName = std::string(a_typeAsString->c_str(), a_typeAsString->length() - 2);
				}

				if (baseName == kNone) {
					a_typeOut = TypeInfo(); // the array flag is ignored for NONE
					return true;
				}
				if (baseName == kString) {
					a_typeOut = TypeInfo(isArray ? RawType::kStringArray : RawType::kString);
					return true;
				}
				if (baseName == kInt) {
					a_typeOut = TypeInfo(isArray ? RawType::kIntArray : RawType::kInt);
					return true;
				}
				if (baseName == kFloat) {
					a_typeOut = TypeInfo(isArray ? RawType::kFloatArray : RawType::kFloat);
					return true;
				}
				if (baseName == kBool) {
					a_typeOut = TypeInfo(isArray ? RawType::kBoolArray : RawType::kBool);
					return true;
				}

				BSTSmartPointer<ObjectTypeInfo> typeInfo;
				if (!vm->GetScriptObjectType1(baseName, typeInfo) || !typeInfo) {
					a_typeOut = TypeInfo();
					return false;
				}

				auto raw = static_cast<std::uintptr_t>(typeInfo->GetRawType()); // the type id of a class IS its pointer
				if (isArray) {
					raw |= 1;
				}
				a_typeOut = TypeInfo(static_cast<RawType>(raw));
				return true; // the VM's type map keeps the type alive after the local reference is dropped
			}

			IVirtualMachine* vm; // 08
		};

		static_assert(sizeof(VMTypeResolveFunctor) == 0x10);

		// sub_141248ed0 - PackedInstructionStream::GetBitOffsetForInstructionNumber: the bit offset of the zero-based instruction number, found by skipping instructions one at a time;
		// numInstructionBits when the stream ends first or an instruction cannot be decoded
		std::uint32_t GetBitOffsetForInstructionNumber(const ByteCode::PackedInstructionStream& a_stream, std::uint32_t a_instructionNumber)
		{
			BSBitReader reader;
			reader.seek(a_stream.instructions, 0);

			std::uint32_t skipped = 0;
			bool decoded = true;
			while (reader.getBitPosition(a_stream.instructions) < a_stream.numInstructionBits && skipped < a_instructionNumber) {
				++skipped;
				decoded = a_stream.VisitNextInstructionOperands(reader, &ByteCode::Argument::SkipFromBitStream);
				if (!decoded) {
					break;
				}
			}

			const auto position = reader.getBitPosition(a_stream.instructions);
			return decoded && position < a_stream.numInstructionBits ? position : a_stream.numInstructionBits; // the original re-seats the reader at the end, which is the same value
		}

		// TODO: sub_1412380e0 - fills the variable name -> slot map of a type; native as LinkerProcessor::PopulateVariableSlotMap (private)
		void PopulateVariableSlotMap(BSTSmartPointer<ObjectTypeInfo>& a_type, BSTScrapHashMap<BSFixedString, std::uint32_t>* a_map)
		{
			LinkerProcessor::PopulateVariableSlotMap(a_type, *a_map, true);
		}

		// sub_141251380 - ReadableStringTable::SkipString: consumes a string index and discards it
		bool SkipString(ReadableStringTable* a_strings, LoadStorageWrapper* a_storage)
		{
			std::uint32_t unused = 0;
			return a_strings->ReadIndex(a_storage, unused); // sub_1412513b0
		}

		// sub_141248b70 - ByteCode::Argument::ReadFromStorage: a type byte, then the value for the types that carry one; mirror of WriteArgument
		bool ReadArgument(ByteCode::Argument& a_argument, ReadableStringTable* a_strings, LoadStorageWrapper* a_storage)
		{
			using ErrorCode = BSStorageDefs::ErrorCode;

			a_argument = ByteCode::Argument(); // the None argument

			std::uint8_t type = 0;
			if (a_storage->ReadValue(type) != ErrorCode::kSuccess) {
				return false;
			}

			switch (type) {
			case 0: // None
				return true;
			case 1: // Identifier
			{
				BSFixedString name("");
				const bool ok = a_strings->ReadString(a_storage, name);
				a_argument.SetIdentifier(name); // assigned even after a failed read, as in the original
				return ok;
			}
			case 2: // String
			{
				BSFixedString text("");
				const bool ok = a_strings->ReadString(a_storage, text);
				a_argument.SetString(text);
				return ok;
			}
			case 3: // Int
			{
				std::int32_t value = 0;
				const bool ok = a_storage->ReadValue(value) == ErrorCode::kSuccess;
				a_argument.SetInt(value);
				return ok;
			}
			case 4: // Float
			{
				std::uint32_t bits = 0;
				const bool ok = a_storage->ReadValue(bits) == ErrorCode::kSuccess;
				a_argument.SetFloat(std::bit_cast<float>(bits));
				return ok;
			}
			case 5: // Bool
			{
				std::uint8_t value = 0;
				const bool ok = a_storage->ReadValue(value) == ErrorCode::kSuccess;
				a_argument.SetBool(value != 0);
				return ok;
			}
			default: // 6 and 7 (variable indices) are never written, and anything above is invalid
				return false;
			}
		}

		void GetArgumentVarName(const ByteCode::Argument& a_argument, BSFixedString& a_out)
		{
			if (a_argument.GetType() == ByteCode::Argument::Type::kIdentifier) {
				a_out = a_argument.GetString();
			} else {
				a_out = BSFixedString("");
			}
		}

		// ByteCode::PendingInstruction (BN): the instruction being read; the layout is the engine's, it is handed to unseen engine helpers
		struct PendingInstruction
		{
			UnlinkedTypes::InstructionStream* stream{ nullptr };                        // 00
			std::uint32_t opcode{ 0 };                                                  // 08
			std::uint32_t argCount{ 0 };                                                // 10
			UnlinkedTypes::InstructionStream::InstructionRecord* recordSlot{ nullptr }; // 18
			bool valid{ true };                                                         // 20
		};

		static_assert(sizeof(PendingInstruction) == 0x20);

		// sub_1412824c0 - PendingInstruction::DiscardArguments: takes back the arguments this instruction added to the stream; they are always the last ones of the node list
		void DiscardPendingArguments(PendingInstruction& a_pending)
		{
			auto* stream = a_pending.stream;
			auto* node = stream->tailNode;
			if (!node) {
				return;
			}

			stream->argumentCount -= a_pending.argCount;

			UnlinkedTypes::InstructionNode* emptied = nullptr; // a node that gave all its arguments back; unlinked at the start of the next round
			while (a_pending.argCount != 0) {
				if (emptied) {
					node = emptied->prev;
					node->next = nullptr;
					stream->tailNextLink = &node->next;
					stream->threadScrapHeap->Deallocate(emptied);
					stream->tailNode = node;
					emptied = nullptr; // the original leaves it set, but it is always overwritten before it could be used again
				}

				const std::uint32_t nodeCount = node->argCount;
				std::uint32_t take = a_pending.argCount;
				if (take >= nodeCount) {
					emptied = node;
					take = nodeCount;
				}
				node->argCount = nodeCount - take;
				a_pending.argCount -= take;

				for (std::uint32_t i = 0; i < take; ++i) {
					node->args[nodeCount - 1 - i].~Argument(); // BSFixedString::Release for identifier and string arguments
				}
			}
		}

		// sub_141282290 - finishes the instruction: rewrites legacy property calls, drops the arguments of a broken instruction and writes its record
		void FinishPendingInstruction(PendingInstruction& a_pending)
		{
			if (!a_pending.valid) {
				a_pending.opcode = 0;
				DiscardPendingArguments(a_pending);
			}

			a_pending.recordSlot->opcode = a_pending.opcode;
			a_pending.recordSlot->info = static_cast<std::uint16_t>(a_pending.argCount); // low 16 bits = the argument count; sub_141285ac0 then destroys the array (PendingInstruction's destructor here)
		}

		// sub_141281930 - UnlinkedTypes::InstructionStream::ReadFromStorage: reads the opcodes and their arguments; mirror of the WriteInstructionsFunctor
		bool ReadUnlinkedInstructions(UnlinkedTypes::InstructionStream& a_stream, ReadableStringTable* a_strings, LoadStorageWrapper* a_storage, std::uint8_t a_major, std::uint8_t a_minor, const char* a_relPath, ErrorLogger* a_logger)
		{
			using ErrorCode = BSStorageDefs::ErrorCode;
			using Severity = ErrorLogger::Severity;
			using ArgType = ByteCode::Argument::Type;

			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk17);

			constexpr std::uint32_t kOpcodeCount = 0x24;
			const auto* definitions = reinterpret_cast<const ByteCode::InstructionDefinition*>(REL::Offset(0x1842750).address()); // kInstructionDefsC

			const auto post = [&](Severity a_severity, const char* a_format, auto... a_args) {
				char message[0x400];
				std::snprintf(message, sizeof(message), a_format, a_args...);
				FormatAndPostErrorNoStack(a_logger, a_severity, "%s : %s", a_relPath, message);
			};

			bool ok = true;
			for (std::uint32_t index = 0; index < a_stream.functionCodeSize && ok; ++index) {
				std::uint8_t opcode = 0;
				const bool read = a_storage->ReadValue(opcode) == ErrorCode::kSuccess;
				if (!read) {
					FormatAndPostErrorNoStack(a_logger, Severity::kFatal, "%s : %s", a_relPath, "Error reading instruction opcode from store.");
					ok = false;
				} else if (opcode >= kOpcodeCount) {
					post(Severity::kError, "Unknown opcode: 0x%Xh", static_cast<unsigned>(opcode));
					ok = false;
					continue;
				}

				// after a failed opcode read the original carries on with opcode 0, whose version check cannot fail
				const auto& definition = definitions[opcode];
				if (a_major < static_cast<std::uint8_t>(definition.majorVersion) ||
				    (a_major == static_cast<std::uint8_t>(definition.majorVersion) && a_minor < static_cast<std::uint8_t>(definition.minorVersion))) {
					post(Severity::kError, "Opcode too new for file version: 0x%Xh", static_cast<unsigned>(opcode));
					ok = false;
				}
				if (!ok) {
					continue;
				}

				const auto argumentSlots = static_cast<std::uint32_t>(std::strlen(definition.opCodeArgs));

				PendingInstruction pending{};
				pending.stream = &a_stream;
				pending.opcode = opcode;
				pending.recordSlot = a_stream.recordWriteCursor;
				pending.valid = true;
				++a_stream.recordWriteCursor; // one 0xC-byte record

				std::uint32_t slot = 0;
				std::int32_t variableArgsLeft = 0; // rbx_2: arguments of the current '*' slot still to come
				while (slot < argumentSlots) {
					ByteCode::Argument argument;
					if (!ReadArgument(argument, a_strings, a_storage)) {
						post(Severity::kError, "Failed to read argument %u on instruction %u (%s)", slot, index, definition.opCodeName);
						pending.valid = false;
						ok = false;
					}

					if (ok) {
						bool argumentOk = true;
						bool isCount = false;  // rsi_2: this argument only announces the variable-length ones
						bool reported = false; // the error was already posted
						const char* expected = "";

						const auto type = argument.GetType();
						switch (definition.opCodeArgs[slot]) {
						case '*':
							if (variableArgsLeft == 0) {
								isCount = true;
								std::int32_t count = 0;
								if (type == ArgType::kInt) {
									count = argument.GetInt(); // GetIntLiteral_141247fa0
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
								BSFixedString name("");
								GetArgumentVarName(argument, name);
								argument.SetString(name); // the identifier becomes a string argument holding its name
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
							break; // any argument
						}

						if (!argumentOk) {
							post(Severity::kError, "Argument %u on instruction %s must be %s", slot, definition.opCodeName, expected);
							pending.valid = false;
							ok = false;
						} else if (!reported && !isCount) {
							a_stream.AddArgument(argument); // sub_141282110
							++pending.argCount;
						}
					}

					if (variableArgsLeft == 0) {
						++slot;
					}
					if (!ok) {
						break;
					}
				}

				FinishPendingInstruction(pending);
			}
			return ok;
		}
	}

	// sub_141280b70 - replaces the local/member variable index operands with identifier names, the inverse of LinkerProcessor::ResolveVariableReferences
	static void ResolveVariableNames(UnlinkedTypes::InstructionStream* stream, const Internal::VDescTable& a_descTable, const BSScrapArray<BSFixedString>* a_memberVariableNames,
		ErrorLogger* a_logger, const BSFixedString& a_objectTypeName, const BSFixedString& a_functionName)
	{
		using Type = ByteCode::Argument::Type;

		for (auto* node = stream->instructionListHead; node != nullptr; node = node->next) {
			for (std::uint32_t i = 0; i < node->argCount; ++i) {
				auto& argument = node->args[i];

				if (argument.GetType() == Type::kMemberVarIdx && a_memberVariableNames) {
					const auto index = argument.GetMemberVarIdx();
					bool resolved = false;

					if (index == 0) {
						argument.SetIdentifier("self"); // data_1431D0C20
						resolved = true;
					} else if (index == 1) {
						argument.SetIdentifier("::State"); // data_1431D0C18
						resolved = true;
					} else if (index - 2 < a_memberVariableNames->size()) {
						const BSFixedString name = (*a_memberVariableNames)[index - 2];
						if (!name.empty()) {
							// the original compares against the interned empty string
							argument.SetIdentifier(name);
							resolved = true;
						}
					}

					if (!resolved) {
						FormatAndPostErrorNoStack(a_logger, ErrorLogger::Severity::kError, "Failed to find member variable %u used in %s.%s()", index, a_objectTypeName.c_str(), a_functionName.c_str());
					}
				} else if (argument.GetType() == Type::kLocalVarIdx) {
					const auto index = argument.GetLocalVarIdx();
					if (index >= a_descTable.totalEntries) {
						FormatAndPostErrorNoStack(a_logger, ErrorLogger::Severity::kError, "Failed to find local variable %u used in %s.%s()", index, a_objectTypeName.c_str(), a_functionName.c_str());
					} else {
						argument.SetIdentifier(a_descTable.entries[index].first);
					}
				}
			}
		}
	}

	// sub_1412830b0 - fills an UnlinkedTypes::Function from a loaded IFunction (header, params, locals, decompiled instruction stream)
	static void BuildUnlinkedFunction(UnlinkedTypes::Function& a_out, BSTSmartPointer<IFunction>* a_function,
		BSScrapArray<BSFixedString>* a_memberVariableNames, ErrorLogger* a_logger)
	{
		// Reset unlinked function
		a_out = {};

		auto* function = a_function->get();
		if (!function) {
			return;
		}

		// original wraps the string stores in a TLS[0x768] = 0x17 scope (allocation category?), omitted
		{
			BSFixedString returnTypeName("");
			FormatTypeName(function->GetReturnType(), returnTypeName); // TypeInfo::GetDisplayName_141253750
			a_out.returnTypeName = returnTypeName;
		}
		a_out.docString = function->GetDocString();
		a_out.isNative = function->GetIsNative();
		a_out.isGlobal = function->GetIsStatic();
		a_out.functionType = function->GetFunctionType();
		a_out.userFlags = function->GetUserFlags();

		a_out.paramNameArray.resize(function->GetParamCount());
		a_out.paramTypeArray.resize(function->GetParamCount());
		for (std::uint32_t i = 0; i < a_out.paramNameArray.size(); ++i) {
			BSFixedString name("");
			TypeInfo type;
			function->GetParam(i, name, type);

			BSFixedString typeName("");
			FormatTypeName(type, typeName);
			a_out.paramNameArray[i] = name;
			a_out.paramTypeArray[i] = typeName;
		}

		if (a_out.isNative) {
			a_out.localNameArray.clear();
			a_out.localTypeArray.clear();
			return;
		}

		auto* scriptFunction = static_cast<Internal::ScriptFunction*>(function); // the HLIL reads ScriptFunction fields directly
		auto& descTable = scriptFunction->descTable;

		a_out.localNameArray.resize(descTable.totalEntries - descTable.paramCount);
		a_out.localTypeArray.resize(descTable.totalEntries - descTable.paramCount);
		for (std::uint32_t i = 0; i < a_out.localNameArray.size(); ++i) {
			const std::uint32_t index = descTable.paramCount + i;
			// original: index >= totalEntries -> EmptyDescTableEntry_141247c50 (unreachable here)
			const auto& entry = descTable.entries[index];

			BSFixedString typeName("");
			FormatTypeName(entry.second, typeName);
			a_out.localNameArray[i] = entry.first;
			a_out.localTypeArray[i] = typeName;
		}

		const auto instructionCount = scriptFunction->instructions.GetInstructionNumberForOffset(scriptFunction->instructions.numInstructionBits);

		UnlinkedTypes::InstructionStream stream(instructionCount);                                                                     // InstructionStream::InstructionStream(unsigned int)_141280330
		stream.UnpackFrom(scriptFunction->instructions);                                                                               // CALL(0x12815D0, void, UnlinkedTypes::InstructionStream*, RE::BSScript::ByteCode::PackedInstructionStream*)(&stream, &scriptFunction->instructions);  // sub_1412815d0
		ResolveVariableNames(&stream, descTable, a_memberVariableNames, a_logger, function->GetObjectTypeName(), function->GetName()); // CALL(0x1280B70, void, UnlinkedTypes::InstructionStream*, Internal::VDescTable*, BSScrapArray<BSFixedString>*, ErrorLogger*, const BSFixedString*, const BSFixedString*)(&stream, &descTable, a_memberVariableNames, a_logger, &function->GetObjectTypeName(), &function->GetName());  // sub_141280b70 - the decompile

		a_out.instructionStream = std::move(stream);
		// stream now holds the output's previous contents (empty after the reset) and is destroyed here, ~InstructionStream_141280500
	}

	// sub_1412381b0 - the type's member variable names in slot order (ancestors first)
	static void GetMemberVariableNames(ObjectTypeInfo* a_type, BSScrapArray<BSFixedString>& a_out)
	{
		// first pass sizes the array: the walk visits exactly the kLinkedValid chain the original sums variableCount over
		std::uint32_t total = 0;
		a_type->ForEachVariable(ObjectTypeInfo::WalkerMode::ParentsFirst, [&total](const BSFixedString&, const TypeInfo&) {
			++total;
			return true;
		});

		a_out.clear(); // original replaces *out (its old contents end up in the destroyed local)
		a_out.reserve(total);
		a_type->ForEachVariable(ObjectTypeInfo::WalkerMode::ParentsFirst, [&a_out](const BSFixedString& a_name, const TypeInfo&) {
			a_out.push_back(a_name); // sub_140AFA330
			return true;
		});
	}

	// sub_1412476a0 - builds the UnlinkedTypes::Function description of a frame's function
	static bool GetUnlinkedFunction(BSTSmartPointer<IFunction>* a_function, BSTSmartPointer<ObjectTypeInfo>* a_frameType, VirtualMachine* a_vm, UnlinkedTypes::Function* a_out)
	{
		auto* function = a_function->get();

		if (function->GetIsStatic()) {
			BuildUnlinkedFunction(*a_out, a_function, nullptr, a_vm->GetErrorLogger()); // CALL(0x12830B0, Fn, UnlinkedTypes::Function*, BSTSmartPointer<IFunction>*, BSScrapArray<BSFixedString>*, ErrorLogger*)(a_out, a_function, nullptr, a_vm->GetErrorLogger());  // sub_1412830b0
			return true;
		}

		BSTSmartPointer<ObjectTypeInfo> current = *a_frameType;
		const BSFixedString objectTypeName = function->GetObjectTypeName(); // copy

		while (current && current->name.c_str() != objectTypeName.c_str()) {
			current = current->parentTypeInfo;
		}

		if (!current) {
			return false;
		}

		BSScrapArray<BSFixedString> memberVariableNames;
		GetMemberVariableNames(current.get(), memberVariableNames);
		BuildUnlinkedFunction(*a_out, a_function, &memberVariableNames, a_vm->GetErrorLogger()); //CALL(0x12830B0, Fn, UnlinkedTypes::Function*, BSTSmartPointer<IFunction>*, BSScrapArray<BSFixedString>*, ErrorLogger*)(a_out, a_function, &memberVariableNames, a_vm->GetErrorLogger());  // sub_1412830b0
		return true;
	}


	// TODO: Should be more appropriately placed
	static void RegisterVariableStrings(Variable& a_var, IVMSaveLoadInterface* a_saveInterface)
	{
		auto* stringTable = const_cast<WritableStringTable*>(a_saveInterface->GetWritableStringTable2());
		if (a_var.IsObject() || a_var.IsObjectArray()) {
			// class-typed: object or object array, the type word is the ObjectTypeInfo* (bit 0 = array)
			stringTable->RegisterWritableString(a_var.GetType().GetTypeInfo()->name);
		} else if (a_var.IsString()) {
			stringTable->RegisterWritableString(a_var.GetString());
		}
	}

	// UnlinkedTypes::Function::sub_141283710 - registers every string an unlinked function description carries
	static void RegisterUnlinkedFunctionStrings(UnlinkedTypes::Function* a_function, WritableStringTable* a_stringTable)
	{
		a_stringTable->RegisterWritableString(a_function->returnTypeName); // RegisterString_141251990 on the first member
		a_stringTable->RegisterWritableString(a_function->docString);

		for (std::uint32_t i = 0; i < a_function->paramNameArray.size(); ++i) {
			a_stringTable->RegisterWritableString(a_function->paramNameArray[i]);
			a_stringTable->RegisterWritableString(a_function->paramTypeArray[i]);
		}

		if (a_function->isNative) {
			return;
		}

		for (std::uint32_t i = 0; i < a_function->localNameArray.size(); ++i) {
			a_stringTable->RegisterWritableString(a_function->localNameArray[i]);
			a_stringTable->RegisterWritableString(a_function->localTypeArray[i]);
		}

		// UnlinkedTypes::(anon)::CollectStringsFunctor : InstructionStream::InstructionFunctor - {vtable, stringTable}

		class CollectStringsFunctor : public UnlinkedTypes::InstructionStream::InstructionFunctor
		{
		public:
			explicit CollectStringsFunctor(WritableStringTable* a_stringTable) :
				stringTable(a_stringTable) {}

			~CollectStringsFunctor() override = default;

			bool VisitArgument(RE::BSScript::ByteCode::Argument& a_arg) override // VisitArgument_141285510
			{
				auto arg = reinterpret_cast<ByteCode::Argument*>(&a_arg);
				if (arg->IsIdentifier() || arg->IsString()) {
					stringTable->RegisterWritableString(arg->GetString());
				}
				return true;
			}

			bool VisitInstruction([[maybe_unused]] std::uint32_t opCode, [[maybe_unused]] std::uint32_t info) override
			{
				return true;
			}

			WritableStringTable* stringTable;
		} functor{ a_stringTable };

		a_function->instructionStream.ForEachInstruction(functor); // CALL(0x12817A0, void, UnlinkedTypes::InstructionStream*, CollectStringsFunctor*)(&a_function->instructionStream, &functor);  // sub_1412817a0
	}

	// BSScript::StackFrame::sub_141242cd0 - registers the strings a frame refers to (owner/function/state names, unlinked function metadata, self, frame variables)
	static void RegisterStackFrameStrings(StackFrame* a_frame, IVMSaveLoadInterface* a_saveInterface, VirtualMachine* a_vm)
	{
		auto* stringTable = const_cast<WritableStringTable*>(a_saveInterface->GetWritableStringTable2());

		stringTable->RegisterWritableString(a_frame->owningObjectType->name);
		auto* function = a_frame->owningFunction.get();
		stringTable->RegisterWritableString(function->GetObjectTypeName());
		stringTable->RegisterWritableString(function->GetName());
		if (!function->GetIsStatic()) {
			stringTable->RegisterWritableString(function->GetStateName());
		}

		UnlinkedTypes::Function unlinked; // original: Function_141246FB0 ctor
		if (GetUnlinkedFunction(&a_frame->owningFunction, &a_frame->owningObjectType, a_vm, &unlinked)) {
			// sub_1412476a0
			RegisterUnlinkedFunctionStrings(&unlinked, stringTable);
		}

		RegisterVariableStrings(a_frame->self, a_saveInterface);

		auto* stack = a_frame->parent;
		const std::uint32_t pageHint = stack->GetPageForFrame(a_frame);
		for (std::uint32_t i = 0; i < a_frame->size; ++i) {
			RegisterVariableStrings(stack->GetStackFrameVariable(a_frame, i, pageHint), a_saveInterface);
		}
	}

	// sub_1412786c0 - writes the tasklet's resume reason, the last byte of a stack body
	static bool WriteCodeTasklet(const RE::BSScript::Internal::CodeTasklet* a_tasklet, BSStorage* a_storage)
	{
		return a_storage->WriteValue(static_cast<std::uint8_t>(a_tasklet->resumeReason.get())) == BSStorageDefs::ErrorCode::kSuccess;
	}

	// sub_141283a60 - writes an unlinked function: return type, docstring, flags, parameters, locals and instructions
	static bool WriteUnlinkedFunction(const UnlinkedTypes::Function& a_function, WritableStringTable* a_stringTable, BSStorage* a_storage)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		std::uint8_t flags = 0;
		if (a_function.isGlobal) {
			flags |= 1;
		}
		if (a_function.isNative) {
			flags |= 2;
		}

		// u16 count, then a (name, type) string index pair per entry
		const auto writePairs = [&](const BSScrapArray<BSFixedString>& a_names, const BSScrapArray<BSFixedString>& a_types) {
			if (a_storage->WriteValue(static_cast<std::uint16_t>(a_names.size())) != ErrorCode::kSuccess) {
				return false;
			}
			for (std::uint32_t i = 0; i < a_names.size(); ++i) {
				if (!a_stringTable->WriteStringIndex(a_storage, a_names[i]) ||
				    !a_stringTable->WriteStringIndex(a_storage, a_types[i])) {
					return false;
				}
			}
			return true;
		};

		const bool ok = a_stringTable->WriteStringIndex(a_storage, a_function.returnTypeName) &&
		                a_stringTable->WriteStringIndex(a_storage, a_function.docString) &&
		                a_storage->WriteValue(a_function.userFlags) == ErrorCode::kSuccess &&
		                a_storage->WriteValue(flags) == ErrorCode::kSuccess &&
		                writePairs(a_function.paramNameArray, a_function.paramTypeArray);
		if (!ok) {
			return false;
		}

		if (a_function.isNative) {
			return a_storage->WriteValue(std::uint16_t{ 0 }) == ErrorCode::kSuccess && // locals
			       a_storage->WriteValue(std::uint16_t{ 0 }) == ErrorCode::kSuccess;   // opcodes
		}

		if (!writePairs(a_function.localNameArray, a_function.localTypeArray) ||
		    a_storage->WriteValue(static_cast<std::uint16_t>(a_function.instructionStream.functionCodeSize)) != ErrorCode::kSuccess) {
			return false;
		}

		// UnlinkedTypes::(anon)::WriteInstructionsFunctor : InstructionStream::InstructionFunctor - {vtable, stringTable, storage, opCode, argIndex, info, ok}
		class WriteInstructionsFunctor : public UnlinkedTypes::InstructionStream::InstructionFunctor
		{
		public:
			WriteInstructionsFunctor(WritableStringTable* a_stringTable, BSStorage* a_storage) :
				stringTable(a_stringTable), storage(a_storage) {}

			~WriteInstructionsFunctor() override = default;

			bool VisitArgument(ByteCode::Argument& a_arg) override // Func1_1412850a0
			{
				ok = ok && a_arg.SaveToStorage(storage, stringTable); // sub_141248990

				if (ok) {
					using OpCode = CodeTasklet::OpCode;

					// info is the total argument count, so the variable argument count is what remains after the fixed operands
					std::uint32_t fixedCount = 0;
					if (opCode == std::to_underlying(OpCode::kCALLMETHOD) || opCode == std::to_underlying(OpCode::kCALLSTATIC)) {
						fixedCount = 3;
					} else if (opCode == std::to_underlying(OpCode::kCALLPARENT)) {
						fixedCount = 2;
					}

					if (fixedCount != 0 && argIndex == fixedCount - 1) {
						ByteCode::Argument varArgCount; // sub_1412480e0 builds this from info - fixedCount
						varArgCount.SetInt(static_cast<std::int32_t>(info - fixedCount));
						ok = varArgCount.SaveToStorage(storage, stringTable);
					}
				}

				++argIndex;
				return ok;
			}

			bool VisitInstruction(std::uint32_t a_opCode, std::uint32_t a_info) override // Func2_141284ff0
			{
				opCode = a_opCode;
				argIndex = 0;
				info = a_info;
				ok = ok && storage->WriteValue(static_cast<std::uint8_t>(a_opCode)) == BSStorageDefs::ErrorCode::kSuccess;
				return ok;
			}

			WritableStringTable* stringTable; // 08
			BSStorage* storage;               // 10
			std::uint32_t opCode{ 0 };        // 18
			std::uint32_t argIndex{ 0 };      // 1C
			std::uint32_t info{ 0 };          // 20
			bool ok{ true };                  // 24
		};

		WriteInstructionsFunctor functor(a_stringTable, a_storage); // vfuncs unseen
		a_function.instructionStream.ForEachInstruction(functor);
		return functor.ok;
	}

	// sub_1412430c0 - writes one stack frame: variable count, flags, function identity, the unlinked function, the instruction ordinal, self and the frame variables
	static bool WriteStackFrame(StackFrame* a_frame, BSStorage* a_storage, IVMSaveLoadInterface* a_saveInterface, VirtualMachine* a_vm, VMStackID a_stackID, std::uint32_t a_index)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		auto* function = a_frame->owningFunction.get();
		const bool isStatic = function->GetIsStatic();
		const auto functionType = function->GetFunctionType();
		auto* stringTable = a_saveInterface->GetWritableStringTable();

		std::uint8_t flags = 0;
		if (isStatic) {
			flags |= 1;
		}
		if (a_frame->instructionsValid) {
			flags |= 2;
		}

		bool ok = a_storage->WriteValue(a_frame->size) == ErrorCode::kSuccess &&
		          a_storage->WriteValue(flags) == ErrorCode::kSuccess &&
		          a_storage->WriteValue(static_cast<std::uint8_t>(functionType)) == ErrorCode::kSuccess &&
		          stringTable->WriteStringIndex(a_storage, a_frame->owningObjectType->name) &&
		          stringTable->WriteStringIndex(a_storage, function->GetObjectTypeName()) &&
		          stringTable->WriteStringIndex(a_storage, function->GetName());

		if (ok && !isStatic && functionType == IFunction::FunctionType::kNormal) {
			ok = stringTable->WriteStringIndex(a_storage, function->GetStateName());
		}

		if (ok) {
			UnlinkedTypes::Function unlinked; // original: Function_141246FB0 ctor, inlined dtor afterwards
			ok = GetUnlinkedFunction(&a_frame->owningFunction, &a_frame->owningObjectType, a_vm, &unlinked) &&
			     a_storage->WriteValue(std::uint8_t{ 3 }) == ErrorCode::kSuccess && // opcode version major
			     a_storage->WriteValue(std::uint8_t{ 2 }) == ErrorCode::kSuccess && // opcode version minor
			     WriteUnlinkedFunction(unlinked, stringTable, a_storage);           // CALL(0x1283A60, bool, UnlinkedTypes::Function*, WritableStringTable*, BSStorage*)(&unlinked, stringTable, a_storage);  // sub_141283a60, unseen
		}

		std::uint32_t instructionPointer = a_frame->instructionPointer;
		if (!function->GetIsNative()) {
			instructionPointer = static_cast<Internal::ScriptFunction*>(function)->instructions.GetInstructionNumberForOffset(instructionPointer);
		}

		ok = ok &&
		     a_storage->WriteValue(instructionPointer) == ErrorCode::kSuccess &&
		     a_frame->self.SaveToStorage(a_storage, a_saveInterface);

		auto* stack = a_frame->parent;
		const std::uint32_t pageHint = stack->GetPageForFrame(a_frame);
		for (std::uint32_t i = 0; ok && i < a_frame->size; ++i) {
			ok = stack->GetStackFrameVariable(a_frame, i, pageHint).SaveToStorage(a_storage, a_saveInterface);
		}

		if (!ok) {
			char message[1024];
			std::snprintf(message, sizeof(message), "Failed to write stack frame %u in stack %u to save", a_index, static_cast<std::uint32_t>(a_stackID));
			a_vm->FormatAndPostMessage(message, IVirtualMachine::Severity::kError);
		}

		return ok;
	}

	// sub_141244fc0 - writes a stack body: state, freeze state, return value, flags, type, next stack id, callback record, frames, tasklet
	static bool WriteStackBody(Stack* a_stack, BSStorage* a_storage, IVMSaveLoadInterface* a_saveInterface, VirtualMachine* a_vm, IStackCallbackSaveInterface* a_callbackSaveInterface)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		std::uint8_t flags = 0;
		if (a_stack->nextStack) {
			flags |= 1;
		}
		if (a_stack->owningTasklet) {
			flags |= 2;
		}

		const bool ok = a_storage->WriteValue(static_cast<std::uint8_t>(a_stack->state.get())) == ErrorCode::kSuccess &&
		                a_storage->WriteValue(static_cast<std::uint8_t>(a_stack->freezeState.get())) == ErrorCode::kSuccess &&
		                a_stack->returnValue.SaveToStorage(a_storage, a_saveInterface) &&
		                a_storage->WriteValue(flags) == ErrorCode::kSuccess &&
		                a_storage->WriteValue(static_cast<std::uint8_t>(a_stack->stackType.get())) == ErrorCode::kSuccess;
		if (!ok) {
			return false;
		}

		if (a_stack->nextStack && a_storage->WriteValue(a_stack->nextStack->stackID) != ErrorCode::kSuccess) {
			return false;
		}

		if (!a_callbackSaveInterface->SaveCallback(a_storage, a_stack->callback) ||
		    a_storage->WriteValue(a_stack->frames) != ErrorCode::kSuccess) {
			return false;
		}

		if (a_stack->frames != 0) {
			const auto postMismatch = [&](const char* a_detail) {
				char message[1024];
				std::snprintf(message, sizeof(message), "Internal stack frame count doesn't match actual frame count (%s) in stack %u", a_detail, static_cast<std::uint32_t>(a_stack->stackID));
				a_vm->FormatAndPostMessage(message, IVirtualMachine::Severity::kError);
			};

			BSScrapArray<StackFrame*> frames;
			frames.resize(a_stack->frames);

			auto index = a_stack->frames;
			auto frame = a_stack->top;
			while (frame && index > 0) {
				// the top frame is last, so the array reads oldest first
				frames[--index] = frame;
				frame = frame->previousFrame;
			}
			if (index != 0) {
				postMismatch("internal count too big");
				return false;
			}
			if (frame) {
				postMismatch("internal count too small");
				return false;
			}

			for (std::uint32_t i = 0; i < frames.size(); ++i) {
				if (!WriteStackFrame(frames[i], a_storage, a_saveInterface, a_vm, a_stack->stackID, i)) {
					// StackFrame writer, unseen
					return false;
				}
			}
		}

		return !a_stack->owningTasklet || WriteCodeTasklet(a_stack->owningTasklet.get(), a_storage); // CALL(0x12786C0, bool, a_stack->owningTasklet.get(), a_storage);  // CodeTasklet writer, unseen
	}


	// sub_1412453e0 - writes the body of a null stack: zero version bytes, a None return value, zero flags, an empty callback record and no frames
	static bool WriteNullStackBody(BSStorage* a_storage, IVMSaveLoadInterface* a_saveInterface, IStackCallbackSaveInterface* a_callbackSaveInterface)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const bool ok = a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess &&
		                a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess &&
		                Variable().SaveToStorage(a_storage, a_saveInterface) &&
		                a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess &&
		                a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess;
		if (!ok) {
			return false;
		}

		BSTSmartPointer<IStackCallbackFunctor> noFunctor;
		return a_callbackSaveInterface->SaveCallback(a_storage, noFunctor) &&    // IStackCallbackSaveInterface slot 2
		       a_storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess; // frame count
	}


	// sub_141270ab0 - writes one stack record: its id, then its body; a null stack gets the null record
	bool VirtualMachine::WriteStack(SaveStorageWrapper* a_wrapper, VMStackID a_stackID, Stack* a_stack)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		if (!a_stack) {
			bool ok = a_wrapper->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess;
			ok = ok && WriteNullStackBody(a_wrapper, this, stackCallbackSaveInterface); // CALL(0x12453E0, bool, BSStorage*, IVMSaveLoadInterface*, IStackCallbackSaveInterface*)(a_wrapper, this, stackCallbackSaveInterface);  // sub_1412453e0
			if (!ok) {
				FormatAndPostMessage("Failed to write Null stack to save game", Severity::kError);
				return false;
			}
			FormatAndPostMessage("Null stack written to save game", Severity::kWarning);
			return true;
		}

		const bool ok = a_wrapper->WriteValue(a_stack->stackID) == ErrorCode::kSuccess && WriteStackBody(a_stack, a_wrapper, this, this, stackCallbackSaveInterface); // CALL(0x1244FC0, bool, Stack*, BSStorage*, IVMSaveLoadInterface*, VirtualMachine*, IStackCallbackSaveInterface*)(a_stack, a_wrapper, this, this, stackCallbackSaveInterface);  // sub_141244fc0
		if (!ok) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write stack %u to save game", static_cast<unsigned>(a_stackID));
			FormatAndPostMessage(message, Severity::kError);
		}
		return ok;
	}

	// sub_141254cc0 - registers a member variable's name and its type's display name ("Form", "Int[]", ...)
	static std::uint64_t RegisterVariableInfoStrings(WritableStringTable* a_stringTable, const BSFixedString& a_name, const TypeInfo& a_type)
	{
		a_stringTable->RegisterWritableString(a_name);

		BSFixedString displayName("");       // original: copy of defaultBSFixedString, the interned empty string
		FormatTypeName(a_type, displayName); // TypeInfo::GetDisplayName_141253750
		a_stringTable->RegisterWritableString(displayName);
		return 1;
	}

	// TODO: Have in a more appropriate place
	// sub_141253050 - registers an ObjectTypeInfo and its ancestors (until one is already present) in the writable type table,
	// adding each new type's name and strings to the writable string table
	void RegisterTypeHierarchy(BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo> >** a_typeTable,
		BSTSmartPointer<ObjectTypeInfo>& a_type, IVMSaveLoadInterface* a_saveInterface)
	{
		auto* stringTable = a_saveInterface->GetWritableStringTable();

		BSTSmartPointer<ObjectTypeInfo> current = a_type;
		// TODO: Original logic does `GetOrCreateTypeTable`. Shouldn't be an issue with earlier logic already creating, but still a divergence
		auto* typeTable = *a_typeTable; // WriteableTypeTable::GetOrCreate_141253380

		while (current != nullptr) {
			// insert 0x1254750 + double 0x12554A0 retry == CLIB emplace (find first, grows itself)
			if (!typeTable->emplace(current->name, current).second) {
				break; // already registered, so its ancestors are too
			}

			stringTable->RegisterWritableString(current->name);

			auto* stringTableLocal = stringTable; // original passes the address of a local copy of the table pointer
			current->ForEachVariable(ObjectTypeInfo::WalkerMode::SelfOnly, [stringTableLocal](const BSFixedString& a_name, const TypeInfo& a_type) {
				return RegisterVariableInfoStrings(stringTableLocal, a_name, a_type) == 1; // sub_141254cc0, always 1, so the walk never stops early
			});

			current = current->parentTypeInfo; // then release the old
		}
	}

	// TODO: Have in a more appropriate place
	// BSScript::Object::SaveStrings_1412337a0 - registers the strings an object holds directly
	static void RegisterObjectStrings(Object* a_object, IVMSaveLoadInterface* a_saveInterface)
	{
		auto* stringTable = const_cast<WritableStringTable*>(a_saveInterface->GetWritableStringTable2());
		stringTable->RegisterWritableString(a_object->currentState);

		RegisterTypeHierarchy(a_saveInterface->GetWritableTypeTable(), a_object->type, a_saveInterface); // CALL(0x1253050, void, const BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>**, BSTSmartPointer<ObjectTypeInfo>*, IVMSaveLoadInterface*)(a_saveInterface->GetWritableTypeTable2(), &a_object->type, a_saveInterface);

		if (!a_object->constructed) {
			return;
		}

		const auto count = a_object->type->GetTotalNumVariables();
		for (std::uint32_t i = 0; i < count; ++i) {
			RegisterVariableStrings(a_object->variables[i], a_saveInterface);
		}
	}

	// BSScript::Stack::sub_141244f60 - registers the strings a stack holds: its return value and every frame's
	static void RegisterStackStrings(Stack* a_stack, IVMSaveLoadInterface* a_saveInterface, VirtualMachine* a_vm)
	{
		RegisterVariableStrings(a_stack->returnValue, a_saveInterface); // sub_141236000

		for (auto* frame = a_stack->top; frame != nullptr; frame = frame->previousFrame) {
			RegisterStackFrameStrings(frame, a_saveInterface, a_vm); // CALL(0x1242CD0, void, StackFrame*, IVMSaveLoadInterface*, VirtualMachine*)(frame, a_saveInterface, a_vm);  // sub_141242cd0
		}
	}

	// sub_141242060 - registers an array's strings: the element class name (class-typed arrays) and every element's strings
	static void RegisterArrayStrings(Array* a_array, IVMSaveLoadInterface* a_saveInterface)
	{
		// the original normalises class types to kObject / kObjectArray first, only a class element type without the array bit registers its name
		const auto& elementType = a_array->type_info();
		if (elementType.IsObject()) {
			auto* stringTable = const_cast<WritableStringTable*>(a_saveInterface->GetWritableStringTable2());
			stringTable->RegisterWritableString(elementType.GetTypeInfo()->name);
		}

		for (auto& element : *a_array) {
			RegisterVariableStrings(element, a_saveInterface); // sub_141236000
		}
	}

	// sub_141282a30 - UnlinkedTypes::Function::ConvertFunction; the port has it as LinkerProcessor::ConvertFunction (private), which only reads Object::fileName (offset 0),
	// so the original is called with the file name where it expects the object
	// TODO: This is the same as LinkerProcessor::ConvertFunction. Should consolidate
	bool ConvertUnlinkedFunction(UnlinkedTypes::Function* a_function, const BSFixedString& a_fileName, const BSFixedString& a_typeName, const BSFixedString& a_stateName, const BSFixedString& a_functionName,
		BSTScrapHashMap<BSFixedString, std::uint32_t>* a_slotMap, UnlinkedTypes::ConvertTypeFunctor* a_functor, ErrorLogger* a_logger, BSTSmartPointer<IFunction>& a_out)
	{
		return LinkerProcessor::ConvertFunction(a_function, a_fileName, a_typeName, a_stateName, a_functionName, a_slotMap, a_functor, nullptr, a_logger, a_out);
	}

	// sub_141283fe0 - UnlinkedTypes::Function::ReadFromStorage: return type, docstring, flags, parameters, locals and instructions; mirror of WriteUnlinkedFunction
	bool ReadUnlinkedFunction(UnlinkedTypes::Function& a_function, ReadableStringTable* a_strings, LoadStorageWrapper* a_storage, std::uint8_t a_major, std::uint8_t a_minor, bool a_readDocStrings, const char* a_relPath, ErrorLogger* a_logger)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		bool ok = true;
		const auto fail = [&](const char* a_message) {
			FormatAndPostErrorNoStack(a_logger, ErrorLogger::Severity::kError, "%s : %s", a_relPath, a_message);
			ok = false;
		};

		BSFixedString returnTypeName("");
		if (a_strings->ReadString(a_storage, returnTypeName)) {
			a_function.returnTypeName = returnTypeName;
		} else {
			fail("Error reading function return type from store.");
		}

		if (ok) {
			BSFixedString docString; // starts without data, not as '', and is assigned as such when the doc string is skipped
			// 0x1251240 differs from ReadString only by assigning '' on a failed read, which is dropped (the function fails then)
			const bool docOk = a_readDocStrings ? a_strings->ReadString(a_storage, docString) : SkipString(a_strings, a_storage);
			if (docOk) {
				a_function.docString = docString;
			} else {
				fail("Error reading function docstring from store.");
			}
		}

		std::uint32_t userFlags = 0; // ReadValue only assigns on success
		if (ok && a_storage->ReadValue(userFlags) != ErrorCode::kSuccess) {
			fail("Error reading function user-flags from store.");
		}
		a_function.userFlags = userFlags;

		std::uint8_t flags = 0;
		if (ok && a_storage->ReadValue(flags) != ErrorCode::kSuccess) {
			fail("Error reading function flags from store.");
		}
		a_function.isNative = (flags >> 1) & 1; // stored even after a failed read
		a_function.isGlobal = flags & 1;

		std::uint16_t paramCount = 0;
		if (ok && a_storage->ReadValue(paramCount) != ErrorCode::kSuccess) {
			fail("Error reading function param count from store.");
		}

		{
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk17); // SetParamArraySize_141286290
			a_function.paramNameArray.resize(paramCount);
			a_function.paramTypeArray.resize(paramCount);
		}

		for (std::uint16_t i = 0; ok && i < paramCount; ++i) {
			BSFixedString name("");
			BSFixedString type("");
			if (!a_strings->ReadString(a_storage, name)) {
				fail("Error reading function parameter name from store.");
			} else if (a_strings->ReadString(a_storage, type)) {
				TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk17);
				a_function.paramNameArray[i] = name;
				a_function.paramTypeArray[i] = type;
			} else {
				fail("Error reading function parameter type from store.");
			}
		}

		std::uint16_t localCount = 0;
		if (ok && a_storage->ReadValue(localCount) != ErrorCode::kSuccess) {
			fail("Error reading function locals count from store.");
			return false; // before the local arrays are sized
		}

		{
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk17);
			a_function.localNameArray.resize(localCount);
			a_function.localTypeArray.resize(localCount);
		}

		for (std::uint16_t i = 0; ok && i < localCount; ++i) {
			BSFixedString name("");
			BSFixedString type("");
			if (!a_strings->ReadString(a_storage, name)) {
				fail("Error reading function local name from store.");
			} else if (a_strings->ReadString(a_storage, type)) {
				TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk17);
				a_function.localNameArray[i] = name;
				a_function.localTypeArray[i] = type;
			} else {
				fail("Error reading function type name from store."); // sic: the locals' type message
			}
		}

		if (ok) {
			std::uint16_t codeSize = 0;
			if (a_storage->ReadValue(codeSize) != ErrorCode::kSuccess) {
				fail("Error reading function code size from store.");
			} else if (codeSize != 0) {
				UnlinkedTypes::InstructionStream stream(codeSize);
				ok = ReadUnlinkedInstructions(stream, a_strings, a_storage, a_major, a_minor, a_relPath, a_logger);
				if (ok) {
					a_function.instructionStream = std::move(stream); // swap: stream now holds the previous, empty contents and is freed on scope exit
				}
			}
		}
		return ok;
	}


	// the closure state sub_141254d70 receives, layout must match the original
	struct WriteContext
	{
		BSStorage* storage;               // 00
		WritableStringTable* stringTable; // 08
		bool ok;                          // 10
		std::int32_t unk;                 // 14
	};

	static_assert(sizeof(WriteContext) == 0x18);

	// sub_14123bd30 - PropertyTypeInfo::Initialize: the constructor over raw memory (the caller destroys it)
	PropertyTypeInfo* InitializeProperty(PropertyTypeInfo* a_property)
	{
		return ::new(a_property) PropertyTypeInfo{
			.parentObjName = BSFixedString(""),
			.propertyName = BSFixedString(""),
			.type = TypeInfo(),
			.permissions = {},
			.pad1C = 0,
			.getFunction = nullptr,
			.setFunction = nullptr,
			.autoVarIndex = -1,
			.userFlags = 0,
			.docString = BSFixedString(""),
		};
	}

	// sub_14123af20 - ObjectTypeInfo::BinarySearch<PropertyInfo>: the property with this name (case-insensitive) in the sorted property array, nullptr when absent
	const ObjectTypeInfo::PropertyInfo* FindPropertyInfo(const ObjectTypeInfo::PropertyInfo* a_array, std::uint32_t a_count, const char* a_name)
	{
		std::uint32_t low = 0;
		std::uint32_t high = a_count;
		while (low < high) {
			// the original is a do-while guarded by count != 0, the same thing
			const std::uint32_t mid = (low + high) >> 1;
			const int result = _stricmp(a_name, a_array[mid].name.c_str());
			if (result < 0) {
				high = mid;
			} else if (result > 0) {
				low = mid + 1;
			} else {
				return &a_array[mid];
			}
		}
		return nullptr;
	}


	// the property of this type (not its parents) with this name, if the type is linked far enough: valid, or invalid too when a_requireLinked is false
	const ObjectTypeInfo::PropertyInfo* LookupOwnProperty(ObjectTypeInfo* a_type, const BSFixedString& a_name, bool a_requireLinked)
	{
		using State = ObjectTypeInfo::LinkValidState;

		const auto state = a_type->linkedValid;
		if (state == State::kLinkedValid || (!a_requireLinked && state == State::kLinkedInvalid)) {
			return FindPropertyInfo(a_type->GetPropertyIter(), a_type->GetNumProperties(), a_name.c_str());
		}
		return nullptr;
	}

	// sub_141237730 - ObjectTypeInfo::HasProperty
	bool HasProperty(ObjectTypeInfo* a_type, const BSFixedString& a_name, bool a_requireLinked)
	{
		return LookupOwnProperty(a_type, a_name, a_requireLinked) != nullptr;
	}

	// sub_1412377c0 - ObjectTypeInfo::GetProperty: copies this type's property of that name into a_out (raw memory, constructed here); the parents are not searched
	PropertyTypeInfo* GetProperty(ObjectTypeInfo* a_type, PropertyTypeInfo* a_out, const BSFixedString& a_name, bool a_requireLinked)
	{
		InitializeProperty(a_out);
		if (const auto* found = LookupOwnProperty(a_type, a_name, a_requireLinked)) {
			*a_out = found->info; // PropertyTypeInfo::operator=, sub_140909d90
		}
		return a_out;
	}

	// sub_1412493c0 - CRC32 of the packed instruction data (rounded up to whole u32 words); 0 for an empty stream
	std::uint32_t GetInstructionStreamChecksum(const ByteCode::PackedInstructionStream& a_stream)
	{
		if (!a_stream.instructions || a_stream.numInstructionBits == 0) {
			return 0;
		}
		const std::size_t byteCount = ((a_stream.numInstructionBits + 0x1F) >> 3) & 0x1FFFFFFC;
		return detail::GenerateCRC32({ static_cast<const std::uint8_t*>(a_stream.instructions), byteCount }); // sub_140c06490, seeded with 0
	}

	// sub_1412473e0 - are the in-game and the saved function the same: signature, local variables and instruction count (not the opcodes)
	bool FunctionsMatch(const BSTSmartPointer<IFunction>& a_lhs, const BSTSmartPointer<IFunction>& a_rhs)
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
			BSFixedString lhsName("");
			BSFixedString rhsName("");
			TypeInfo lhsType;
			TypeInfo rhsType;
			lhs->GetParam(i, lhsName, lhsType);
			rhs->GetParam(i, rhsName, rhsType);
			if (!(lhsName == rhsName) || rhsType != lhsType) {
				return false;
			}
		}

		if (lhs->GetIsNative()) {
			return true;
		}

		// both are script functions: the original reads their descriptor tables and instruction streams directly
		auto* lhsScript = static_cast<Internal::ScriptFunction*>(lhs);
		auto* rhsScript = static_cast<Internal::ScriptFunction*>(rhs);

		const std::uint32_t localCount = lhsScript->descTable.totalEntries - lhsScript->descTable.paramCount;
		if (localCount != static_cast<std::uint32_t>(rhsScript->descTable.totalEntries - rhsScript->descTable.paramCount)) {
			return false;
		}

		// an index past the table reads the static empty entry (EmptyDescTableEntry, sub_141247c50)
		static const BSTTuple<BSFixedString, TypeInfo> emptyEntry{ BSFixedString(""), TypeInfo() };
		const auto entryAt = [](const Internal::VDescTable& a_table, std::uint32_t a_index) -> const BSTTuple<BSFixedString, TypeInfo>& {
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


	// sub_141243650 - reads one stack frame: the functions it runs, where it stopped, self and its variables; mirror of WriteStackFrame
	bool VirtualMachine::ReadStackFrame(StackFrame* a_frame, LoadStorageWrapper* a_storage, BSTSmartPointer<Stack>* a_stack, std::uint32_t a_index, bool* a_bOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		using Function = UnlinkedTypes::Function;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto post = [&](Severity a_severity, const char* a_format, auto... a_args) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, a_args...);
			FormatAndPostMessage(message, a_severity);
		};
		const auto stackID = static_cast<std::uint32_t>((*a_stack)->stackID);
		auto* parent = a_frame->parent;

		a_frame->instructionsValid = true; // the saved flag is read but ignored

		std::uint8_t flags = 0;
		bool ok = a_storage->ReadValue(flags) == ErrorCode::kSuccess;
		bool frameOk = true; // arg_8: also the objectOk flag of every Variable::Load

		std::uint8_t functionType = 0;
		std::uint8_t type = 0;
		ok = ok && a_storage->ReadValue(type) == ErrorCode::kSuccess;
		if (ok) {
			if (type < 3) {
				functionType = type;
			} else {
				post(Severity::kWarning, "Function type is out of range. Stack frame %u in stack %u will not be resumed", a_index, stackID);
				frameOk = false;
			}
		}

		auto* strings = GetReadableStringTable();

		BSFixedString typeName("");
		ok = ok && strings->ReadString(a_storage, typeName);
		// an assignment in the original: it overwrites the flag, an earlier failure is lost
		frameOk = GetScriptObjectType1(typeName, a_frame->owningObjectType) && a_frame->owningObjectType != nullptr;

		BSTSmartPointer<ObjectTypeInfo> functionObjectType;
		ok = ok && strings->ReadString(a_storage, typeName); // the same string again: the object type of the function itself
		frameOk = GetScriptObjectType1(typeName, functionObjectType) && functionObjectType && frameOk;

		BSTSmartPointer<IFunction> gameFunction;
		BSFixedString functionName("");
		const BSFixedString emptyStateName(""); // data_1431d0920, the empty state
		BSFixedString stateName = emptyStateName;
		ok = ok && strings->ReadString(a_storage, functionName);

		if (functionType != 0) {
			if (ok && functionObjectType && HasProperty(functionObjectType.get(), functionName, true)) {
				alignas(PropertyTypeInfo) std::byte propertyStorage[sizeof(PropertyTypeInfo)];
				auto* property = reinterpret_cast<PropertyTypeInfo*>(propertyStorage);
				GetProperty(functionObjectType.get(), property, functionName, true);
				if (functionType != 1) {
					property->GetSetFunction(gameFunction);
				} else {
					property->GetGetFunction(gameFunction);
				}
				std::destroy_at(property);
			}
		} else if ((flags & 1) == 0) {
			ok = ok && strings->ReadString(a_storage, stateName);
			if (ok && functionObjectType) {
				functionObjectType->LookupMemberFunction(stateName, functionName, gameFunction, true);
			}
		} else if (ok) {
			if (functionObjectType) {
				functionObjectType->LookupStaticFunction(functionName, gameFunction, true);
			}
		}

		// the function as it was saved, converted to a runnable one
		BSTSmartPointer<IFunction> savedFunction;
		if (ok) {
			std::uint8_t major = 0;
			std::uint8_t minor = 0;
			const bool versionsOk = a_storage->ReadValue(major) == ErrorCode::kSuccess && a_storage->ReadValue(minor) == ErrorCode::kSuccess;

			static const BSFixedString sourceFileName("<savegame>");
			Function unlinked;
			auto* logger = GetErrorLogger();

			if (!versionsOk || !ReadUnlinkedFunction(unlinked, strings, a_storage, major, minor, false, sourceFileName.c_str(), logger)) {
				ok = false;
			} else {
				VMTypeResolveFunctor functor{ this };
				auto* convertFunctor = reinterpret_cast<UnlinkedTypes::ConvertTypeFunctor*>(&functor);

				if (!unlinked.isGlobal) {
					if (functionObjectType) {
						if (functionObjectType->linkedValid != ObjectTypeInfo::LinkValidState::kLinkedValid) {
							frameOk = false;
							post(Severity::kWarning, "Object %s is flagged as invalid. Stack frame %u in stack %u will not be resumed", typeName.c_str(), a_index, stackID);
						} else {
							BSTScrapHashMap<BSFixedString, std::uint32_t> slotMap;
							PopulateVariableSlotMap(functionObjectType, &slotMap);
							frameOk = ConvertUnlinkedFunction(&unlinked, sourceFileName, typeName, stateName, functionName, &slotMap, convertFunctor, logger, savedFunction);
						}
					}
				} else {
					frameOk = ConvertUnlinkedFunction(&unlinked, sourceFileName, typeName, stateName, functionName, nullptr, convertFunctor, logger, savedFunction);
				}
			}
		}

		auto& owningFunction = a_frame->owningFunction;
		if (!gameFunction) {
			if (!savedFunction) {
				owningFunction = nullptr;
			} else {
				post(Severity::kWarning, "Function %s.%s.%s in stack frame %u in stack %u doesn't exist in the in-game resource files - using version from save", typeName.c_str(), stateName.c_str(), functionName.c_str(), a_index, stackID);
				owningFunction = savedFunction;
			}
		} else if (savedFunction) {
			if (FunctionsMatch(gameFunction, savedFunction)) {
				owningFunction = gameFunction;
			} else {
				const bool gameNative = gameFunction->GetIsNative();
				const bool savedNative = !gameNative && savedFunction->GetIsNative();
				if (gameNative || !savedNative) {
					post(Severity::kWarning, "Function %s.%s.%s in stack frame %u in stack %u differs from the in-game resource files - using version from save", typeName.c_str(), stateName.c_str(), functionName.c_str(), a_index, stackID);
					owningFunction = savedFunction;
				} else {
					post(Severity::kError, "Function %s.%s.%s in stack frame %u in stack %u is native in the save, but non-native in game. Cannot restore function.", typeName.c_str(), stateName.c_str(), functionName.c_str(), a_index, stackID);
					a_frame->instructionsValid = false;
					owningFunction = nullptr;
				}
			}
		} else {
			owningFunction = gameFunction;
		}

		bool frameRead = false; // r13_2
		if (ok && a_storage->ReadValue(a_frame->instructionPointer) == ErrorCode::kSuccess) {
			if (auto* function = owningFunction.get(); function && !function->GetIsNative()) {
				a_frame->instructionPointer = GetBitOffsetForInstructionNumber(static_cast<Internal::ScriptFunction*>(function)->instructions, a_frame->instructionPointer);
			}
			frameRead = a_frame->self.ReadFromStorage(a_storage, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), &frameOk);
		}

		// the first page of the stack that holds the frame (pages.size() when none does)
		std::uint32_t pageHint = 0;
		if (parent->pages.size() > 0) {
			bool found = false;
			while (!found) {
				auto* page = parent->pages[pageHint].page.get();
				const auto* begin = reinterpret_cast<const char*>(page) + 4;
				const auto* frame = reinterpret_cast<const char*>(a_frame);
				if (frame < begin || frame >= begin + page->pageSize) {
					++pageHint;
				} else {
					found = true;
				}
				if (pageHint >= parent->pages.size()) {
					break;
				}
			}
		}

		bool sizeOk = true; // r12_1
		if (frameRead) {
			if (auto* function = owningFunction.get()) {
				sizeOk = a_frame->size == function->GetStackFrameSize();
				if (sizeOk) {
					BSFixedString paramName("");
					TypeInfo paramType;
					const auto paramCount = function->GetParamCount();
					for (std::uint32_t i = 0; i < paramCount; ++i) {
						function->GetParam(i, paramName, paramType);
						const Variable typed(paramType);
						parent->GetStackFrameVariable(a_frame, i, pageHint) = typed; // CalculateVariablePosition + the slot
					}
					function->InsertLocals(a_frame);
				}
			}
		}

		Variable loaded;
		for (std::uint32_t i = 0; i < a_frame->size && frameRead; ++i) {
			frameRead = loaded.ReadFromStorage(a_storage, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), &frameOk);
			if (frameRead && sizeOk) {
				auto& slot = parent->GetStackFrameVariable(a_frame, i, pageHint);
				sizeOk = loaded.GetType() == slot.GetType();
				if (!sizeOk) {
					post(Severity::kWarning, "Variable %u in stack frame %u in stack %u loaded from save doesn't match compiled type - this function will be prevented from running", i, a_index, stackID);
				} else {
					slot = loaded;
				}
			}
		}

		if (!frameRead || !frameOk) {
			post(Severity::kError, "Failed to read stack frame %u in stack %u from save", a_index, stackID);
		}

		if (!a_frame->instructionsValid || !sizeOk) {
			char stateText[0x400];
			strcpy_s(stateText, sizeof(stateText), "the empty state");
			if (!(stateName == emptyStateName)) {
				std::snprintf(stateText, sizeof(stateText), "the \"%s\" state", stateName.c_str());
			}
			post(Severity::kWarning, "Function %s.%s in %s differs since this save game was made - function will not be resumed", typeName.c_str(), functionName.c_str(), stateText);
		}

		if (!*a_bOk || !frameOk || !sizeOk || !a_frame->instructionsValid) {
			*a_bOk = false;
		} else {
			*a_bOk = true;
			if (frameRead) {
				GetSavePatcherInterface()->PatchStackFrame(a_frame, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this));
			}
		}
		return frameRead;
	}

	// sub_141254f50
	static bool WriteVariableInfo(WriteContext* a_context, const BSFixedString& a_name, const TypeInfo& a_type)
	{
		++a_context->unk;
		a_context->ok = a_context->ok && a_context->stringTable->WriteStringIndex(a_context->storage, a_name);

		BSFixedString displayName("");
		FormatTypeName(a_type, displayName); // TypeInfo::GetDisplayName_141253750
		a_context->ok = a_context->ok && a_context->stringTable->WriteStringIndex(a_context->storage, displayName);
		return a_context->ok;
	}

	// sub_141254d70 - writes one type: name index, parent name index ("" when there is none), variable count, then the variables
	static bool WriteTypeTableEntry(WriteContext* a_context, const BSFixedString* a_name, BSTSmartPointer<ObjectTypeInfo>* a_type)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		a_context->unk = 0;

		const auto writeStringIndex = [a_context](const BSFixedString& a_string) {
			return a_context->stringTable->WriteStringIndex(a_context->storage, a_string);
		};

		ObjectTypeInfo* type = a_type->get();
		const BSTSmartPointer<ObjectTypeInfo> parent = type->parentTypeInfo; // keeps the parent alive while it is written

		a_context->ok = a_context->ok && writeStringIndex(*a_name);
		a_context->ok = a_context->ok && writeStringIndex(parent ? parent->name : BSFixedString("")); // QEmptyString

		if (type->linkedValid != ObjectTypeInfo::LinkValidState::kLinkedValid) {
			a_context->ok = a_context->ok && a_context->storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess;
		} else {
			const std::uint32_t variableCount = type->variableCount;
			a_context->ok = a_context->ok && a_context->storage->WriteValue(variableCount) == ErrorCode::kSuccess;
			if (a_context->ok) {
				type->ForEachVariable(ObjectTypeInfo::WalkerMode::SelfOnly, [a_context](const BSFixedString& a_name, const TypeInfo& a_type) {
					return WriteVariableInfo(a_context, a_name, a_type);
				});
				// CALL(0x1254180, void, ObjectTypeInfo*, WriteContext*, std::uint32_t)(type, a_context, 1);  // sub_141254180 - the callback increments a_context->unk per variable written
			}
			// original quirk: this overwrites ok, so a failure above is masked when the type has no variables
			a_context->ok = a_context->unk == static_cast<std::int32_t>(variableCount);
		}
		return a_context->ok;
	}

	// sub_141253280 - writes the number of types, then each type through the per-entry writer
	static bool WriteTypeTable(BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo> >** a_table, BSStorage* a_storage, IVMSaveLoadInterface* a_saveInterface)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		auto* map = *a_table;
		if (!map) {
			return false;
		}

		if (a_storage->WriteValue(map->size()) != ErrorCode::kSuccess) {
			return false;
		}

		WriteContext context{ a_storage, a_saveInterface->GetWritableStringTable(), true, 0 };
		for (auto& [name, type] : *map) {
			if (!WriteTypeTableEntry(&context, &name, &type)) {
				// sub_141254d70
				break;
			}
		}
		return context.ok;
	}

	bool VirtualMachine::SaveGame(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool a_bForceResetState)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		constexpr std::uint16_t kSaveVersion = 6;
		static_assert(sizeof(kSaveVersion) == 0x2);
		// Section 0: header (inlined Write<u16>; original has a buffered fast path and a virtual Write path)
		{
			if (const ErrorCode ec = a_wrapper->WriteValue(kSaveVersion); ec != ErrorCode::kSuccess) {
				return false;
			}
		}

		// Section 1: (re)build the writable tables if needed
		if (a_bForceResetState || scriptCount == 0 || arrayCount == 0 ||
		    writableStringTable.stringArray == nullptr || writableStringTable.stringArray->count == 0 ||
		    writeableTypeTable == nullptr || writeableTypeTable->empty()) {
			PrepareSaveTables();
		}

		// Section 2: string + type tables
		bool ok = writableStringTable.SaveToStorage(a_wrapper); // CALL(0x1251A50, bool, WritableStringTable*, SaveStorageWrapper*)(&writableStringTable, a_wrapper);  // sub_141251a50
		if (ok) {
			if (!WriteTypeTable(&writeableTypeTable, a_wrapper, this) /* CALL(0x1253280, bool, BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo>>**, SaveStorageWrapper*, IVMSaveLoadInterface*)(&writeableTypeTable, a_wrapper, this) */) {
				// sub_141253280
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

			ok = ok && WriteObjectTable(a_wrapper, a_handle) &&
			     WriteArrayTable(a_wrapper) &&
			     WriteStackTable(a_wrapper) &&
			     WriteObjects(a_wrapper) &&
			     WriteArrays(a_wrapper) &&
			     WriteStacks(a_wrapper);
		}

		// Section 4
		{
			BSSpinLockGuard guard(funcQueueLock);
			ok = ok && WriteFunctionMessages(a_wrapper); // CALL(0x12693C0, bool, VirtualMachine*, SaveStorageWrapper*, HandleRW*)(this, a_wrapper, a_handle);
		}

		// Section 5
		{
			BSSpinLockGuard guard(suspendQueueLock);
			ok = ok && WriteSuspendedStacks(a_wrapper); // CALL(0x1269B80, bool, VirtualMachine*, SaveStorageWrapper*, HandleRW*)(this, a_wrapper, a_handle);
		}

		// Section 6: NOTE original writes only the head stack's ID (no loop in HLIL) - see flag 2
		{
			BSSpinLockGuard guard(frozenStacksLock);
			if (ok) {
				ok = a_wrapper->WriteValue(frozenStacksCount) == ErrorCode::kSuccess; // CALL(0x2A5010, ErrorCode, SaveStorageWrapper*, std::uint32_t)(a_wrapper, frozenStacksCount) == ErrorCode::kSuccess;  // sub_1402A5010
				if (ok && frozenStacksCount > 0) {
					ok = a_wrapper->WriteValue(frozenStacks->stackID) == ErrorCode::kSuccess; // CALL(0x2A5010, ErrorCode, SaveStorageWrapper*, std::uint32_t)(a_wrapper, frozenStacks->stackID) == ErrorCode::kSuccess;
				}
			}
		}

		// Section 7
		{
			BSSpinLockGuard guard(objectResetLock);
			if (ok) {
				ok = a_wrapper->WriteValue(objectsAwaitingReset.size()) == ErrorCode::kSuccess; // CALL(0x2A5010, ErrorCode, SaveStorageWrapper*, std::uint32_t)(a_wrapper, objectsAwaitingReset.size()) == ErrorCode::kSuccess;
			}
			for (std::uint32_t i = 0; ok && i < objectsAwaitingReset.size(); ++i) {
				ok = a_wrapper->WriteValue(GetObjectSaveID(objectsAwaitingReset[i].get())) == ErrorCode::kSuccess; // ok = CALL(0xC38A90, ErrorCode, SaveStorageWrapper*, Object*)(a_wrapper, obj) == ErrorCode::kSuccess;  // sub_140C38A90 - signature provisional
			}
		}

		// Section 8: always runs
		{
			BSSpinLockGuard guard(queuedUnbindLock);
			if (ok) {
				ok = WriteQueuedUnbinds(a_wrapper); // CALL(0x1269750, bool, VirtualMachine*, SaveStorageWrapper*, HandleRW*)(this, a_wrapper, a_handle);  // sub_141269750
			}
		}
		return ok;
	}

	// sub_1412693c0 - section 4: the function call/return messages that are still waiting to run
	bool VirtualMachine::WriteFunctionMessages(SaveStorageWrapper* a_wrapper)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		if (a_wrapper->WriteValue(uiWaitingFunctionMessages) != ErrorCode::kSuccess) {
			return false; // the original returns here without a message
		}

		bool ok = true;
		{
			// TODO: Fix all this up for proper queue, proper locking, proper iterating
			auto* queue = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
			MessageQueueLockGuard listGuard(queue->lock);
			for (auto* node = queue->head; node != nullptr; node = node->next) {
				ok = reinterpret_cast<FunctionMessage*>(node->elem)->SaveToStorage(a_wrapper, this);
				if (!ok) {
					break;
				}
			}
		}

		for (auto& message : overflowFuncMsgs) {
			// sub_14126be20: a stop-at-first-failure walk that shares ok
			if (!ok) {
				break;
			}
			ok = message.SaveToStorage(a_wrapper, this);
		}

		if (!ok) {
			FormatAndPostMessage("Failed to write function call/return message to save game", Severity::kError);
		}
		return ok;
	}

	// sub_141269b80 - section 5: the stacks waiting to be suspended, then the stacks waiting to be resumed
	bool VirtualMachine::WriteSuspendedStacks(SaveStorageWrapper* a_wrapper)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		using SuspendQueue = BSTCommonStaticMessageQueue<SuspendedStack, 128>;

		bool ok = true; // the original keeps this in the walkers' shared context

		const auto writeEntry = [&](const SuspendedStack& a_entry) {
			ok = ok && a_entry.SaveToStorage(a_wrapper, this); // CALL(0x1256320, bool, SuspendedStack*, BSStorage*, IVMSaveLoadInterface*)(&a_entry, a_wrapper, this);  // sub_141256320, unseen
			return ok;
		};

		// both lists share one shape: a u32 count (ring buffer entries + overflow), then the ring buffer entries, then the overflow entries
		const auto writeList = [&](SuspendQueue* a_queue, BSTArray<SuspendedStack>* a_overflow) {
			if (a_wrapper->WriteValue(static_cast<std::uint32_t>(a_queue->numEntries + a_overflow->size())) != ErrorCode::kSuccess) {
				return false;
			}

			{
				// sub_14126bf80
				MessageQueueLockGuard queueGuard(a_queue->lock);

				auto* entries = reinterpret_cast<SuspendedStack*>(a_queue->queueBuffer);
				std::uint32_t index = a_queue->popIdx;
				for (std::uint32_t remaining = a_queue->numEntries; remaining > 0; --remaining) {
					if (!writeEntry(entries[index])) {
						break;
					}
					index = (index + 1) & 0x7f;
				}
			}

			for (auto& entry : *a_overflow) {
				// sub_14126bed0
				if (!writeEntry(entry)) {
					break;
				}
			}
			return ok;
		};

		const bool listsOk = writeList(stacksToSuspend, stacksToSuspendOverflow) &&
		                     writeList(stacksToResume, stacksToResumeOverflow);
		if (!listsOk) {
			FormatAndPostMessage("Failed to write suspended stack to save game", Severity::kError);
		}
		return listsOk;
	}

	// sub_141269750 - section 8: the queued unbinds, as the object save id and the reference count of each
	bool VirtualMachine::WriteQueuedUnbinds(SaveStorageWrapper* a_wrapper)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		bool ok = a_wrapper->WriteValue(static_cast<std::uint32_t>(queuedUnbinds.size())) == ErrorCode::kSuccess;
		for (auto& unbind : queuedUnbinds) {
			if (!ok) {
				break;
			}
			ok = a_wrapper->WriteValue(GetObjectSaveID(unbind.obj.get())) == ErrorCode::kSuccess &&
			     a_wrapper->WriteValue(unbind.refCount) == ErrorCode::kSuccess;
		}

		if (!ok) {
			FormatAndPostMessage("Failed to write queued unbind array to save game", Severity::kError);
		}
		return ok;
	}

	// sub_14123af20 / sub_14123afb0 - ObjectTypeInfo::BinarySearch<T>: the element named a_name (case-insensitive) in an array sorted by name, nullptr when absent
	template <class T>
	const T* BinarySearchByName(const T* a_array, std::uint32_t a_count, const char* a_name)
	{
		std::uint32_t low = 0;
		std::uint32_t high = a_count;
		while (low < high) {
			const std::uint32_t mid = (low + high) >> 1;
			const int result = _stricmp(a_name, a_array[mid].name.c_str());
			if (result < 0) {
				high = mid;
			} else if (result > 0) {
				low = mid + 1;
			} else {
				return &a_array[mid];
			}
		}
		return nullptr;
	}

	// sub_141237460 - ObjectTypeInfo::GetOwnVariableType: the type of this type's own variable of that name (the parents are not searched); None when absent
	TypeInfo GetOwnVariableType(ObjectTypeInfo* a_type, const BSFixedString& a_name, bool a_requireLinked)
	{
		using State = ObjectTypeInfo::LinkValidState;

		const auto state = a_type->linkedValid;
		if (state == State::kLinkedValid || (!a_requireLinked && state == State::kLinkedInvalid)) {
			if (const auto* found = BinarySearchByName(a_type->GetVariableIter(), a_type->GetNumVariables(), a_name.c_str())) {
				return found->type;
			}
		}
		return TypeInfo();
	}

	// sub_141252ba0 - destroys the readable type table built while loading and frees its scrap block
	void DestroyReadableTypeTable(ReadableTypeTable*& a_slot)
	{
		auto* table = a_slot;
		if (!table) {
			return;
		}

		std::destroy_at(table); // sub_141254370: releases every key and ReadableTypeInfo reference and frees the entries array

		auto* block = reinterpret_cast<std::byte*>(table) - sizeof(ScrapHeap*); // {ScrapHeap* @0, ReadableTypeTable @8}
		(*reinterpret_cast<ScrapHeap**>(block))->Deallocate(block);
		a_slot = nullptr;
	}

	// sub_141252e30 - creates the readable type table on first use, in a scrap block with the ScrapHeap* in front
	static ReadableTypeTable* GetOrCreateReadableTypeTable(ReadableTypeTable*& a_slot)
	{
		if (a_slot != nullptr) {
			return a_slot;
		}

		auto* heap = MemoryManager::GetSingleton()->GetThreadScrapHeap();
		auto* block = static_cast<std::byte*>(heap->Allocate(sizeof(ScrapHeap*) + sizeof(ReadableTypeTable), 8)); // 0x38
		if (block) {
			*reinterpret_cast<ScrapHeap**>(block) = heap;
			a_slot = std::construct_at(reinterpret_cast<ReadableTypeTable*>(block + sizeof(ScrapHeap*))); // sub_1412549b0
		}
		return a_slot;
	}


	// sub_141253970 - resolves a type name as the type table writes it ("Int", "String[]", a class name, ...) back to a TypeInfo
	bool ResolveSavedTypeName(const BSFixedString& a_typeName, IVirtualMachine* a_vm, TypeInfo& a_out)
	{
		using RawType = TypeInfo::RawType;

		struct BuiltIn
		{
			BSFixedString name;
			RawType type;
		};
		static const std::array<BuiltIn, 9> builtIns{ {
			{ BSFixedString("None"), RawType::kNone },
			{ BSFixedString("String"), RawType::kString },
			{ BSFixedString("String[]"), RawType::kStringArray },
			{ BSFixedString("Int"), RawType::kInt },
			{ BSFixedString("Int[]"), RawType::kIntArray },
			{ BSFixedString("Float"), RawType::kFloat },
			{ BSFixedString("Float[]"), RawType::kFloatArray },
			{ BSFixedString("Bool"), RawType::kBool },
			{ BSFixedString("Bool[]"), RawType::kBoolArray },
		} };

		for (const auto& builtIn : builtIns) {
			if (a_typeName == builtIn.name) {
				a_out = TypeInfo(builtIn.type);
				return true;
			}
		}

		BSFixedString baseName = a_typeName;
		bool isArray = false; // StripArraySuffix(*a_typeAsString, baseName);
		if (std::string_view(a_typeName).ends_with("[]")) {
			isArray = true;
			baseName = std::string(a_typeName.c_str(), a_typeName.length() - 2);
		}

		BSTSmartPointer<ObjectTypeInfo> typeInfo;
		if (!a_vm->GetScriptObjectType1(baseName, typeInfo) || !typeInfo || typeInfo->linkedValid != ObjectTypeInfo::LinkValidState::kLinkedValid) {
			a_out = TypeInfo();
			return false;
		}

		auto raw = static_cast<std::uintptr_t>(typeInfo->GetRawType());
		if (isArray) {
			raw |= 1;
		}
		a_out = TypeInfo(static_cast<RawType>(raw));
		return true;
	}

	// sub_141251fc0 - reads the saved type table: one ReadableTypeInfo per saved script type that still exists in the loaded game
	static bool ReadTypeTable(ReadableTypeTable** a_slot, LoadStorageWrapper* a_storage, IVMSaveLoadInterface* a_saveInterface, VirtualMachine* a_vm)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		constexpr std::uint32_t kSkipped = 0xFFFFFFFF;

		const auto warn = [&](const char* a_format, const BSFixedString& a_first, const BSFixedString& a_second = {}, const BSFixedString& a_third = {}) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, a_first.c_str(), a_second.c_str(), a_third.c_str());
			a_vm->FormatAndPostMessage(message, IVirtualMachine::Severity::kWarning);
		};

		std::uint32_t typeCount = 0;
		bool ok = a_storage->ReadValue(typeCount) == ErrorCode::kSuccess;

		auto* table = GetOrCreateReadableTypeTable(*a_slot);
		table->reserve(typeCount); // sub_141255770 (also done when the count read failed)

		auto* strings = a_saveInterface->GetReadableStringTable();

		for (std::uint32_t typeIndex = 0; ok && typeIndex < typeCount; ++typeIndex) {
			BSFixedString scriptName("");
			BSFixedString parentName("");
			std::uint32_t variableCount = 0;

			// header: script name, parent name, variable count. A failure only clears ok; everything below still runs for this type
			ok = strings->ReadString(a_storage, scriptName) &&
			     strings->ReadString(a_storage, parentName) &&
			     a_storage->ReadValue(variableCount) == ErrorCode::kSuccess;

			BSScrapArray<std::uint32_t> variableMap;
			variableMap.reserve(variableCount);

			BSTSmartPointer<ObjectTypeInfo> typeInfo;
			const bool found = a_vm->GetScriptObjectType1(scriptName, typeInfo); // vtable slot 9, GetScriptObjectType1
			const bool valid = found && typeInfo && typeInfo->linkedValid == ObjectTypeInfo::LinkValidState::kLinkedValid;

			BSTScrapHashMap<BSFixedString, std::uint32_t> variableIndices; // actual variable name -> index
			if (valid) {
				LinkerProcessor::PopulateVariableSlotMap(typeInfo, variableIndices, false); // CALL(0x12380E0, void, ObjectTypeInfo*, decltype(variableIndices)*, std::uint32_t)(typeInfo.get(), &variableIndices, 0);  // sub_1412380e0, unseen
			} else {
				warn("Unable to get type %s referenced by the save game. Objects of this type will not be loaded.", scriptName);
			}

			// the variable records are always read, even for an unusable type, so the stream stays aligned
			for (std::uint32_t variable = 0; ok; ++variable) {
				if (variable >= variableCount) {
					if (valid) {
						// the whole type was read: publish it
						BSTSmartPointer<ReadableTypeInfo> node(ReadableTypeInfo::Create());
						if (node) {
							node->parentName = parentName;
							std::swap(node->variableMap, variableMap);
							table->emplace(scriptName, node); // original: insert, doubling and retrying while the table reports full; an existing name keeps its first entry
						}
					}
					break;
				}

				BSFixedString variableName("");
				BSFixedString variableTypeName("");
				ok = strings->ReadString(a_storage, variableName) &&
				     strings->ReadString(a_storage, variableTypeName);

				if (valid) {
					// runs even after a failed read, as in the original
					std::uint32_t mapped = kSkipped;

					const auto it = variableIndices.find(variableName);
					if (it == variableIndices.end()) {
						warn("Variable %s on script %s loaded from save not found within the actual object. This variable will be skipped.", variableName, scriptName);
					} else {
						TypeInfo savedType;
						if (!ResolveSavedTypeName(variableTypeName, a_vm, savedType) /* CALL(0x1253970, bool, const BSFixedString*, VirtualMachine*, TypeInfo*)(&variableTypeName, a_vm, &savedType) */) {
							// sub_141253970, unseen
							warn("Variable %s on script %s has an invalid type %s loaded from save. This variable will be skipped.", variableName, scriptName, variableTypeName);
						} else {
							const TypeInfo actualType = GetOwnVariableType(typeInfo.get(), variableName, true); // *CALL(0x1237460, TypeInfo*, ObjectTypeInfo*, void*, const BSFixedString*, int)(typeInfo.get(), scratch, &variableName, 1);  // sub_141237460, unseen
							if (savedType != actualType) {
								warn("Type of variable %s on script %s, which is %s, doesn't match the type loaded in the actual object. This variable will be skipped.", variableName, scriptName, variableTypeName);
							} else {
								mapped = it->second;
							}
						}
					}

					variableMap.push_back(mapped);
				}
			}
		}

		return ok;
	}

	// DIVERGENCE: Only the current save version format (version 6) is allowed. All older versions are rejected instead of migrating. This is purely for simplicity
	bool VirtualMachine::LoadGame(LoadStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle, bool* a_loadOk, bool* a_saveInvalid)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		constexpr std::uint16_t kCurrentVersion = 6; // the version SaveGame writes

		// the readable tables are cleaned up on every path, the invalid header and too-new version ones included
		const stl::scope_exit tableCleanup{ [&]() noexcept {
			readableStringTable.Clear();
			DestroyReadableTypeTable(readableTypeTable);
		} };

		// Header: the VM save version
		saveGameVersion = 0;
		std::uint16_t version = 0;
		const bool headerRead = a_wrapper->ReadValue(version) == ErrorCode::kSuccess;
		if (headerRead) {
			saveGameVersion = version;
		}

		if (!headerRead || saveGameVersion == 0xFFFF) {
			*a_saveInvalid = true;
			errorLogger->PostErrorImpl("VM tried to load save flagged as invalid. Ignoring load request.", Severity::kError);
			return false;
		}
		*a_saveInvalid = false;

		if (saveGameVersion > kCurrentVersion) {
			char message[0x400];
			std::snprintf(message, sizeof(message), "VM Save file version number is too new. Expected %u or lower, found %u", static_cast<unsigned>(kCurrentVersion), static_cast<unsigned>(saveGameVersion));
			errorLogger->PostErrorImpl(message, Severity::kError);
			return false;
		}

		// DIVERGENCE: Reject legacy saves instead of migrating them, purely for simplicity
		if (saveGameVersion < kCurrentVersion) {
			char message[0x400];
			std::snprintf(message, sizeof(message), "VM Save file version number is too old. Expected %u or higher, found %u", static_cast<unsigned>(kCurrentVersion), static_cast<unsigned>(saveGameVersion));
			errorLogger->PostErrorImpl(message, Severity::kError);
			return false;
		}

		// String and type tables; a failure here does not stop the function, it only keeps the readers below from running
		bool ok = readableStringTable.Init(a_wrapper, StringIndexSize::kLarge); // CALL(0x1250FF0, bool, ReadableStringTable*, LoadStorageWrapper*, StringIndexSize)(&readableStringTable, a_wrapper, saveGameVersion >= 6 ? StringIndexSize::kLarge : StringIndexSize::kSmall);  // ReadableStringTable::Init_141250ff0
		if (ok) {
			ok = ReadTypeTable(&readableTypeTable, a_wrapper, this, this); // was CALL(0x1251FC0, ...)
			if (!ok) {
				errorLogger->PostErrorImpl("Failed to load type table for internal VM save data", Severity::kError);
			}
		} else {
			errorLogger->PostErrorImpl("Failed to load string table for internal VM save data", Severity::kError);
		}

		// stack ids that owned objects pending reset when the game was saved: ReadObjects fills it, the resume fix-up tail below consumes it
		std::set<VMStackID> pendingResetOwners;

		std::uint32_t objectCount = 0;
		std::uint32_t arrayCount = 0;
		std::uint32_t stackCount = 0;

		// Section 3 mirror: object table, array table (v >= 3), stack table, objects, arrays (v >= 3), stacks
		{
			BSSpinLockGuard attachedGuard(attachedScriptsLock);
			BSSpinLockGuard runningGuard(runningStacksLock);
			BSSpinLockGuard arraysGuard(arraysLock);

			ok = ok && ReadObjectTable(a_wrapper, a_handle, &objectCount, a_loadOk);      // CALL(0x1266030, bool, VirtualMachine*, LoadStorageWrapper*, HandleRW*, std::uint32_t*, bool*)(this, a_wrapper, a_handle, &objectCount, a_loadOk);  // sub_141266030
			ok = ok && ReadArrayTable(a_wrapper, &arrayCount, a_loadOk);                  // CALL(0x1267710, bool, VirtualMachine*, LoadStorageWrapper*, std::uint32_t*, bool*)(this, a_wrapper, &arrayCount, a_loadOk);  // sub_141267710
			ok = ok && ReadStackTable(a_wrapper, &stackCount, a_loadOk);                  // CALL(0x1267E30, bool, VirtualMachine*, LoadStorageWrapper*, std::uint32_t*, bool*)(this, a_wrapper, &stackCount, a_loadOk);  // sub_141267e30
			ok = ok && ReadObjects(a_wrapper, objectCount, a_loadOk, pendingResetOwners); // CALL(0x1268780, bool, VirtualMachine*, LoadStorageWrapper*, std::uint32_t, bool*, LoadArena*)(this, a_wrapper, objectCount, a_loadOk, &arena);  // sub_141268780
			ok = ok && ReadArrays(a_wrapper, arrayCount, a_loadOk);                       //CALL(0x1268AE0, bool, VirtualMachine*, LoadStorageWrapper*, std::uint32_t, bool*)(this, a_wrapper, arrayCount, a_loadOk);  // sub_141268ae0
			ok = ok && ReadStacks(a_wrapper, stackCount, a_loadOk);                       // CALL(0x1268E80, bool, VirtualMachine*, LoadStorageWrapper*, std::uint32_t, bool*)(this, a_wrapper, stackCount, a_loadOk);  // sub_141268e80
		}

		// Section 4: function messages
		{
			BSSpinLockGuard guard(funcQueueLock);
			ok = ok && ReadFunctionMessages(a_wrapper, a_loadOk); // CALL(0x1269520, bool, VirtualMachine*, LoadStorageWrapper*, bool*)(this, a_wrapper, a_loadOk);  // sub_141269520
		}

		// Section 5: suspended stacks, the suspend list then the resume list
		{
			BSSpinLockGuard guard(suspendQueueLock);
			ok = ok && ReadSuspendedStackList(a_wrapper, stacksToSuspend, stacksToSuspendOverflow, a_loadOk) &&
			     ReadSuspendedStackList(a_wrapper, stacksToResume, stacksToResumeOverflow, a_loadOk);
			/*ok = ok && CALL(0x1269CE0, bool, VirtualMachine*, LoadStorageWrapper*, SuspendQueue*, BSTArray<SuspendedStack>*, bool*)(this, a_wrapper, stacksToSuspend, stacksToSuspendOverflow, a_loadOk) &&  // sub_141269ce0
			     CALL(0x1269CE0, bool, VirtualMachine*, LoadStorageWrapper*, SuspendQueue*, BSTArray<SuspendedStack>*, bool*)(this, a_wrapper, stacksToResume, stacksToResumeOverflow, a_loadOk);*/
		}

		// Section 6: the frozen stack count and the id of the chain head; the other frozen stacks are linked by their own nextStack ids
		{
			BSSpinLockGuard guard(frozenStacksLock);
			if (ok) {
				std::uint32_t count = 0;
				ok = a_wrapper->ReadValue(count) == ErrorCode::kSuccess;
				if (ok) {
					frozenStacksCount = count;
					if (count > 0) {
						std::uint32_t headID = 0;
						ok = a_wrapper->ReadValue(headID) == ErrorCode::kSuccess;
						if (ok) {
							*a_loadOk = GetStackByID(headID, frozenStacks) && *a_loadOk;
						}
					}
				}
			}
		}

		// Section 7: the objects awaiting reset
		bool objectResetOk = false;
		{
			BSSpinLockGuard guard(objectResetLock);
			std::uint32_t count = 0;
			objectResetOk = ok && a_wrapper->ReadValue(count) == ErrorCode::kSuccess;
			for (std::uint32_t i = 0; objectResetOk && i < count; ++i) {
				VMHandle handle = 0;
				if (!ReadVMHandle(a_wrapper, handle)) {
					objectResetOk = false;
					break;
				}
				BSTSmartPointer<Object> object;
				*a_loadOk = GetSavedObject(handle, object) && *a_loadOk;
				if (object) {
					objectsAwaitingReset.push_back(object);
				}
			}
		}

		// Section 8: queued unbinds (v >= 4)
		bool result = objectResetOk;
		{
			BSSpinLockGuard guard(queuedUnbindLock);
			result = objectResetOk && ReadQueuedUnbinds(a_wrapper, a_loadOk); // CALL(0x1269920, bool, VirtualMachine*, LoadStorageWrapper*, bool*)(this, a_wrapper, a_loadOk);  // sub_141269920
		}

		// Tail: only when ReadObjects found pending-reset objects owned by a stack
		if (!pendingResetOwners.empty()) {
			// Tail: stacks that owned objects pending reset when the game was saved are pulled out of the overflow arrays and suspended again
			if (!pendingResetOwners.empty()) {
				BSSpinLockGuard suspendGuard(suspendQueueLock);

				std::vector<SuspendedStack> ownedStacks; // original: a scrap array

				// sub_14126a7c0 with erase = true
				const auto collect = [&](BSTArray<SuspendedStack>& a_overflow) {
					for (auto it = a_overflow.begin(); it != a_overflow.end();) {
						const auto* stack = it->stack.get();
						if (stack != nullptr && pendingResetOwners.contains(stack->stackID) && stack->state.get() != Stack::State::kRunning) {
							ownedStacks.push_back(*it);
							it = a_overflow.erase(it);
						} else {
							++it;
						}
					}
				};
				collect(*stacksToSuspendOverflow);
				collect(*stacksToResumeOverflow);

				// move up to (collected / 2) + 1 entries out of each ring queue into its overflow array
				const std::uint32_t drainCount = static_cast<std::uint32_t>(ownedStacks.size() >> 1) + 1;
				bool suspendDrained = false;
				bool resumeDrained = false;
				for (std::uint32_t i = 0; (!suspendDrained || !resumeDrained) && i < drainCount; ++i) {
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

				// suspend the collected stacks again; the queues swap roles after every one
				for (const auto& owned : ownedStacks) {
					SuspendStack(owned.stack, owned.funcCallQuery);
					std::swap(stacksToSuspend, stacksToResume);
					std::swap(stacksToSuspendOverflow, stacksToResumeOverflow);
				}
			}
		}

		return result;
	}


	void VirtualMachine::MarkSaveInvalid(BSStorage* a_storage)
	{
		a_storage->WriteValue(std::uint16_t{ 0xFFFF });
	}

	std::uint16_t VirtualMachine::GetSaveGameVersion()
	{
		return saveGameVersion;
	}

	static void DestroyWritableTypeTable(BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo> >*& a_table)
	{
		if (!a_table) {
			return;
		}

		auto* block = reinterpret_cast<std::byte*>(a_table) - 8;
		auto* heap = *reinterpret_cast<ScrapHeap**>(block); // the prefix, as the original reads it
		std::destroy_at(a_table);                           // releases the entries and their buffer through the map's allocator
		heap->Deallocate(block);
		a_table = nullptr;
	}

	void VirtualMachine::CleanupSave()
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		scriptCount = 0;
		arrayCount = 0;
		writableStringTable.Clear();
		DestroyWritableTypeTable(writeableTypeTable); // WritableTypeTable::Clear 0x1253230
	}

	void VirtualMachine::CleanupObjects()
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		BSSpinLockGuard guard(objectLock);

		objectTable.clear();
		arrayTable.clear();

		ProcessArrayCleanup(0.0f);
	}

	// TODO: Should likely be part of IFuncCallQuery
	static void RegisterFuncCallQueryStrings(const BSTSmartPointer<IFuncCallQuery>& a_query, IVMSaveLoadInterface* a_saveInterface)
	{
		using CallType = IFuncCallQuery::CallType;

		CallType callType = CallType::kMember;
		BSTSmartPointer<ObjectTypeInfo> functionTypeInfo;
		BSFixedString name(""); // original: copy of defaultBSFixedString, the interned empty string
		Variable object;
		BSScrapArray<Variable> args;

		auto* stringTable = const_cast<WritableStringTable*>(a_saveInterface->GetWritableStringTable2());
		const bool ok = a_query->GetFunctionCallInfo(callType, functionTypeInfo, name, object, args);

		if (functionTypeInfo) {
			stringTable->RegisterWritableString(functionTypeInfo->name);
		}
		stringTable->RegisterWritableString(name);

		RegisterVariableStrings(object, a_saveInterface); // CALL(0x1236000, void, Variable*, IVMSaveLoadInterface*)(&object, a_saveInterface);  // sub_141236000 - always
		if (ok) {
			for (auto& arg : args) {
				RegisterVariableStrings(arg, a_saveInterface); // 				CALL(0x1236000, void, Variable*, IVMSaveLoadInterface*)(&arg, a_saveInterface);
			}
		}
	}

	void VirtualMachine::DropAllRunningData()
	{
		BREADCRUMB()
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);
		vmTasks.clear();

		{
			BSSpinLockGuard guard(funcQueueLock);
			// TODO: Fixup
			auto* queue = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
			FunctionMessage emptyFunctionMessage{};
			while (queue->Pop(&emptyFunctionMessage)) {}
			overflowFuncMsgs.clear();
			overflowFuncMsgs.shrink_to_fit();
			uiWaitingFunctionMessages = 0;
		}

		{
			BSSpinLockGuard guard(suspendQueueLock);
			SuspendedStack emptySuspendStack{};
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
			auto frozenStack = frozenStacks;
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
			for (auto& [handle, scripts] : attachedScripts) {
				for (auto& script : scripts) {
					if (script.get() != nullptr) {
						script->ReleaseProperties();
					}
				}
				scripts.clear();
			}
			attachedScripts.clear();

			for (const auto& object : objectsAwaitingCleanup) {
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
			for (auto& array : arrays) {
				if (array != nullptr) {
					// TODO: Should this be built into the array?
					for (auto& var : *array) {
						var = Variable();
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

	// closure state of sub_141270710, layout must match the original
	struct AttachedScriptContext
	{
		SaveStorageWrapper* wrapper;                            // 00
		SkyrimScript::SaveFileHandleReaderWriter* handleWriter; // 08
		IObjectHandlePolicy* handlePolicy;                      // 10
		IVMSaveLoadInterface* saveInterface;                    // 18
		VirtualMachine* vm;                                     // 20
		VMHandle handle;                                        // 28
		bool ok;                                                // 30
	};

	static_assert(sizeof(AttachedScriptContext) == 0x38);

	// sub_141270710 - writes one ScriptInstance: object reference, script type name index, handle, DiskLoaded byte
	static bool WriteAttachedScript(AttachedScriptContext* a_context, AttachedScript* a_slot)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		BSFixedString scriptName("");
		std::uint8_t diskLoaded = 0;
		std::uint64_t objectID = 0;
		if (auto* object = a_slot->get()) {
			// get() strips the flag bit
			objectID = a_context->saveInterface->GetObjectSaveID(object);
			diskLoaded = a_slot->DiskLoaded() ? 1 : 0;
			if (const BSTSmartPointer<ObjectTypeInfo> type = object->type) {
				scriptName = type->name;
			}
		}

		if (a_context->ok) {
			a_context->ok = a_context->wrapper->WriteValue(objectID) == ErrorCode::kSuccess; // CALL(0xC38A90, ErrorCode, SaveStorageWrapper*, Object*)(a_context->wrapper, reference) == ErrorCode::kSuccess;  // sub_140c38a90
		}
		if (a_context->ok) {
			a_context->ok = a_context->saveInterface->GetWritableStringTable()->WriteStringIndex(a_context->wrapper, scriptName); // sub_141251cb0
		}
		if (a_context->ok) {
			a_context->ok = a_context->handleWriter->SaveHandle(a_context->wrapper, a_context->handle);
		}
		if (a_context->ok) {
			a_context->ok = a_context->wrapper->WriteValue(diskLoaded) == ErrorCode::kSuccess; // inlined Write<u8>, no swap
		}

		if (!a_context->ok) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

			BSFixedString handleName;
			a_context->handlePolicy->ConvertHandleToString(a_context->handle, handleName);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write object table entry for script %s attached to %s to save game", scriptName.c_str(), handleName.c_str());
			a_context->vm->FormatAndPostMessage(message, ErrorLogger::Severity::kError);
		}
		return a_context->ok;
	}

	// sub_141265df0 - section 3, part 1: the attached scripts, then the objects awaiting cleanup
	bool VirtualMachine::WriteObjectTable(SaveStorageWrapper* a_wrapper, SkyrimScript::SaveFileHandleReaderWriter* a_handle)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const auto fail = [this] {
			FormatAndPostMessage("Unable to write object table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(scriptCount) != ErrorCode::kSuccess) {
			// inlined Write<u32> in the original
			return fail();
		}

		IVMSaveLoadInterface* const saveInterface = this;

		bool ok = true;
		for (auto& [handle, scripts] : attachedScripts) {
			AttachedScriptContext context{ a_wrapper, a_handle, handlePolicy, saveInterface, this, handle, true };
			for (auto& script : scripts) {
				if (!WriteAttachedScript(&context, &script) /*CALL(0x1270710, bool, AttachedScriptContext*, AttachedScript*)(&context, &script) */) {
					// sub_141270710
					break;
				}
			}

			ok = ok && context.ok; // the entry's result is the context flag
			if (!ok) {
				break;
			}
		}
		if (!ok) {
			return fail();
		}

		if (a_wrapper->WriteValue(objectsAwaitingCleanup.size()) != ErrorCode::kSuccess) {
			return fail();
		}
		return WriteDetachedObjects(a_wrapper) ? true : fail();
	}

	void VirtualMachine::PrepareSaveTables()
	{
		using SuspendQueue = BSTCommonStaticMessageQueue<SuspendedStack, 128>;

		scriptCount = 0;
		arrayCount = 0;
		writableStringTable.Clear();
		if (writeableTypeTable != nullptr) {
			DestroyWritableTypeTable(writeableTypeTable);
		}

		writableStringTable.RegisterWritableString("");

		{
			BSSpinLockGuard guard(typeInfoLock);

			auto* typeTable = GetOrCreateWritableTypeTable();
			typeTable->reserve(objectTypeMap.size());
		}

		// Original passes &this->IVMSaveLoadInterface::vtable to every walker (the interface they use to reach the writable tables)
		IVMSaveLoadInterface* const saveInterface = this;

		const auto visitFuncQuery = [&](const BSTSmartPointer<IFuncCallQuery>& a_query) {
			if (a_query) {
				RegisterFuncCallQueryStrings(a_query, saveInterface); // CALL(0x1286C40, void, IFuncCallQuery*, IVMSaveLoadInterface*)(a_query.get(), saveInterface);
			}
		};

		// Guards release in reverse: running stacks, then attached scripts
		{
			BSSpinLockGuard attachedGuard(attachedScriptsLock);
			BSSpinLockGuard runningGuard(runningStacksLock);

			// sub_14126c240: one count per attached-script element (null pointers still counted)
			std::uint32_t attachedScriptCount = 0;
			for (auto& entry : attachedScripts) {
				for (auto& script : entry.second) {
					++attachedScriptCount;
					if (auto* object = script.get()) {
						// get() strips the DiskLoaded flag bit
						RegisterObjectStrings(object, saveInterface);
					}
				}
			}

			for (auto& object : objectsAwaitingCleanup) {
				if (object) {
					RegisterObjectStrings(object.get(), saveInterface);
				}
			}

			for (auto& [id, stack] : allRunningStacks) {
				if (stack) {
					RegisterStackStrings(stack.get(), saveInterface, this); // CALL(0x1244F60, void, Stack*, IVMSaveLoadInterface*, VirtualMachine*)(stack.get(), saveInterface, this);  // sub_141244f60
				}
			}

			scriptCount = attachedScriptCount;
		}

		{
			BSSpinLockGuard arraysGuard(arraysLock);
			ProcessArrayCleanup(0.0f);

			std::uint32_t count = 0; // the walkers never touch the context's arrayCount
			for (auto& array : arrays) {
				++count; // null slots are counted
				if (array) {
					RegisterArrayStrings(array.get(), saveInterface);
				}
			}
			arrayCount = count;
		}

		{
			BSSpinLockGuard funcGuard(funcQueueLock);

			auto* queue = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);
			{
				MessageQueueLockGuard listGuard(queue->lock); // released before the overflow array, as in the original
				for (auto* node = queue->head; node != nullptr; node = node->next) {
					visitFuncQuery(reinterpret_cast<FunctionMessage*>(node->elem)->funcQuery); // every message, no type filter
				}
			}

			for (auto& message : overflowFuncMsgs) {
				visitFuncQuery(message.funcQuery);
			}
		}

		{
			BSSpinLockGuard suspendGuard(suspendQueueLock);

			const auto visitSuspendQueue = [&](SuspendQueue& a_queue, BSTArray<SuspendedStack>& a_overflow) {
				{
					MessageQueueLockGuard queueGuard(a_queue.lock); // sub_14126B460, callee runs under the queue lock
					auto* entries = reinterpret_cast<SuspendedStack*>(a_queue.queueBuffer);
					std::uint32_t index = a_queue.popIdx;
					for (std::uint32_t remaining = a_queue.numEntries; remaining > 0; --remaining) {
						visitFuncQuery(entries[index].funcCallQuery);
						index = (index + 1) & 0x7f;
					}
				}
				for (auto& suspended : a_overflow) {
					visitFuncQuery(suspended.funcCallQuery);
				}
			};

			visitSuspendQueue(*stacksToSuspend, *stacksToSuspendOverflow); // suspend first, then resume
			visitSuspendQueue(*stacksToResume, *stacksToResumeOverflow);
		}
	}


	// sub_14126bb60 - writes the detached objects (awaiting cleanup): save id and script type name index each, stops at the first failure
	bool VirtualMachine::WriteDetachedObjects(SaveStorageWrapper* a_wrapper)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		for (auto& object : objectsAwaitingCleanup) {
			BSFixedString scriptName("");
			std::uint64_t saveID = 0;
			if (auto* current = object.get()) {
				saveID = GetObjectSaveID(current);
				if (const BSTSmartPointer<ObjectTypeInfo> type = current->type) {
					scriptName = type->name;
				}
			}

			const bool ok = a_wrapper->WriteValue(saveID) == ErrorCode::kSuccess && GetWritableStringTable()->WriteStringIndex(a_wrapper, scriptName);
			if (!ok) {
				TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

				char message[0x400];
				std::snprintf(message, sizeof(message), "Failed to write detached object table entry for script %s to save game", scriptName.c_str());
				FormatAndPostMessage(message, Severity::kError);
				return false;
			}
		}
		return true;
	}

	// sub_141269ce0 - one list of section 5: the stacks waiting to be suspended or resumed
	bool VirtualMachine::ReadSuspendedStackList(LoadStorageWrapper* a_storage, BSTCommonStaticMessageQueue<SuspendedStack, 128>* a_queue, BSTArray<SuspendedStack>* a_overflow, bool* a_bLoadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		std::uint32_t count = 0;
		bool ok = a_storage->ReadValue(count) == ErrorCode::kSuccess;

		SuspendedStack suspended{}; // one object for the whole loop, as in the original; Load overwrites it
		BSScrapArray<VMStackID> failedStackIDs;

		for (std::uint32_t i = 0; i < count && ok; ++i) {
			bool recordOk = true;
			ok = ReadSuspendedStack(suspended, a_storage, &recordOk);

			if (!ok || !recordOk) {
				FormatAndPostMessage("Failed to read suspended stack from save game", Severity::kError);
				*a_bLoadOk = false;
				if (suspended.stack) {
					failedStackIDs.push_back(suspended.stack->stackID);
				}
			} else if (!a_queue->Push(&suspended)) {
				a_overflow->push_back(suspended); // copy: IncRef on stack and funcCallQuery
			}
		}

		if (!failedStackIDs.empty()) {
			BSSpinLockGuard runningStacksGuard(runningStacksLock);
			for (const auto stackID : failedStackIDs) {
				if (!allRunningStacks.contains(stackID)) {
					continue;
				}
				const BSTSmartPointer<Stack> stack = allRunningStacks.find(stackID)->second; // a ref outlives the erase
				DiscardRunningStack(stack);
			}
		}
		return ok;
	}

	// sub_141256440 - reads one suspended stack: the stack it belongs to and the pending call if it has one
	bool VirtualMachine::ReadSuspendedStack(SuspendedStack& a_suspended, LoadStorageWrapper* a_storage, bool* a_bOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		std::uint32_t stackID = 0;
		bool ok = a_storage->ReadValue(stackID) == ErrorCode::kSuccess;

		// runs even after a failed read, with id 0; a_suspended.stack is always overwritten
		*a_bOk = GetStackByID(stackID, a_suspended.stack) && a_suspended.stack != nullptr && *a_bOk;

		if (ok) {
			std::uint8_t hasQuery = 0;
			ok = a_storage->ReadValue(hasQuery) == ErrorCode::kSuccess;
			if (ok && hasQuery != 0) {
				return ReadFuncCallQuery(a_storage, a_bOk, a_suspended.funcCallQuery); // a tail call in the original: its result is returned as is, no null check
			}
		}

		a_suspended.funcCallQuery = nullptr;
		return ok;
	}

	// sub_141268ae0 - section 3, part 5: the elements of every saved array
	bool VirtualMachine::ReadArrays(LoadStorageWrapper* a_storage, std::uint32_t a_arrayCount, bool* a_bLoadOk)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard objectGuard(objectLock); // held for the whole loop: Array::Load runs under it

		const auto post = [&](const char* a_format, VMHandle a_id) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, static_cast<std::uint32_t>(a_id));
			FormatAndPostMessage(message, Severity::kError);
		};

		bool ok = true;
		for (std::uint32_t i = 0; ok && i < a_arrayCount; ++i) {
			VMHandle id = 0;
			if (!ReadVMHandle(a_storage, id)) {
				ok = false;
				FormatAndPostMessage("Unable to load array handle from save game", Severity::kError);
				break;
			}

			BSTSmartPointer<Array> array;
			if (const auto it = arrayTable.find(id); it != arrayTable.end()) {
				array = it->second; // may be null
			}

			bool arrayOk = true;
			// Array::Load_141242210 - unseen; with a null array it must still consume the record
			ok = ReadArrayElements(array.get(), a_storage, &arrayOk); // CALL(0x1242210, bool, Array*, LoadStorageWrapper*, IVMSaveLoadInterface*, VirtualMachine*, bool*)(array.get(), a_storage, this, this, &arrayOk);

			if (!array) {
				post("Array 0x%08X not found on load", id);
				*a_bLoadOk = false;
			} else if (!ok || !arrayOk) {
				post("Unable to load array 0x%08X from save game", id);
				*a_bLoadOk = false;
			}
		}

		return ok;
	}

	// sub_141242210 - Array::Load: fills the elements of an array that already has its saved length. A null array consumes nothing
	bool VirtualMachine::ReadArrayElements(Array* a_array, LoadStorageWrapper* a_storage, bool* a_bArrayOk)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);

		if (a_array == nullptr) {
			return true;
		}

		bool ok = true;
		for (std::uint32_t i = 0; i < a_array->size(); ++i) {
			Variable element;
			ok = element.ReadFromStorage(a_storage, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), a_bArrayOk);
			if (!ok) {
				char message[0x400];
				std::snprintf(message, sizeof(message), "Failed to read element data for element %u in array 0x%X from save", i, static_cast<std::uint32_t>(GetArraySaveID(a_array)));
				FormatAndPostMessage(message, Severity::kError);
				break;
			}

			(*a_array)[i] = element;
		}

		return ok;
	}

	// sub_141269920 - section 8: the queued unbinds, as the object and the reference count of each
	bool VirtualMachine::ReadQueuedUnbinds(LoadStorageWrapper* a_storage, bool* a_bLoadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk18);

		std::uint32_t count = 0;
		bool ok = a_storage->ReadValue(count) == ErrorCode::kSuccess;

		for (std::uint32_t i = 0; i < count && ok; ++i) {
			VMHandle id = 0;
			std::uint32_t refCount = 0;
			ok = ReadVMHandle(a_storage, id) && a_storage->ReadValue(refCount) == ErrorCode::kSuccess;

			BSTSmartPointer<Object> object;
			*a_bLoadOk = GetSavedObject(id, object) && *a_bLoadOk; // runs even after a failed read, as in the original

			if (ok && object) {
				queuedUnbinds.push_back({ .obj = object, .refCount = refCount }); // QueuedUnbindsArray::Push_1412711f0
			}
		}

		if (!ok) {
			FormatAndPostMessage("Failed to read queued unbind array from save game", Severity::kError);
		}
		return ok;
	}

	// sub_141287010 - reads the pending call of a function message: call type, object type, function name, self and arguments; mirror of WriteFuncCallQuery
	bool VirtualMachine::ReadFuncCallQuery(LoadStorageWrapper* a_storage, bool* a_bOk, BSTSmartPointer<IFuncCallQuery>& a_out)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		using CallType = IFuncCallQuery::CallType;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		a_out = nullptr;

		std::uint8_t callType = 0;
		bool ok = a_storage->ReadValue(callType) == ErrorCode::kSuccess && callType < 4;

		auto* strings = GetReadableStringTable();

		BSFixedString typeName("");
		BSTSmartPointer<ObjectTypeInfo> objectType;
		ok = ok && strings->ReadString(a_storage, typeName);
		if (!typeName.empty()) {
			// a type that cannot be resolved is not a stream failure, it only clears the caller's flag
			*a_bOk = GetScriptObjectType1(typeName, objectType) && objectType && *a_bOk;
		}

		BSFixedString functionName("");
		ok = ok && strings->ReadString(a_storage, functionName);

		Variable self;
		ok = ok && self.ReadFromStorage(a_storage, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), a_bOk);

		std::uint32_t argCount = 0;
		ok = ok && a_storage->ReadValue(argCount) == ErrorCode::kSuccess; // argCount stays 0 when the read fails

		BSScrapArray<Variable> args;
		args.reserve(argCount);
		Variable arg;
		for (std::uint32_t i = 0; i < argCount && ok; ++i) {
			ok = arg.ReadFromStorage(a_storage, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), a_bOk);
			args.push_back(arg); // appended even when the load failed, as in the original; the array is dropped then
		}

		if (ok) {
			a_out = BSTSmartPointer(new RawFuncCallQuery(static_cast<CallType>(callType), objectType, functionName, self, args));
		}
		return ok;
	}

	// sub_141256180 - reads one queued function message: its type, the stack it belongs to, and the pending call if it has one
	bool VirtualMachine::ReadFunctionMessage(FunctionMessage& a_message, LoadStorageWrapper* a_storage, bool* a_bOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		std::uint8_t type = 0;
		bool ok = a_storage->ReadValue(type) == ErrorCode::kSuccess; // type stays 0 when the read fails
		a_message.type = static_cast<FunctionMessage::Type>(type);   // stored even on failure, as in the original
		ok = ok && type < 3;

		std::uint32_t stackID = 0;
		ok = ok && a_storage->ReadValue(stackID) == ErrorCode::kSuccess;

		*a_bOk = GetStackByID(stackID, a_message.stack) && *a_bOk; // runs even after failed reads, with id 0

		if (ok) {
			std::uint8_t hasQuery = 0;
			ok = a_storage->ReadValue(hasQuery) == ErrorCode::kSuccess;
			if (ok && hasQuery != 0) {
				// no clearing of funcQuery beforehand, ReadFuncCallQuery releases it itself
				const bool loaded = ReadFuncCallQuery(a_storage, a_bOk, a_message.funcQuery);
				return loaded && a_message.funcQuery != nullptr;
			}
		}

		a_message.funcQuery = nullptr;
		return ok;
	}

	// 141269520
	bool VirtualMachine::ReadFunctionMessages(LoadStorageWrapper* a_wrapper, bool* a_bLoadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		std::uint32_t count = 0;
		bool ok = a_wrapper->ReadValue(count) == ErrorCode::kSuccess;
		if (!ok) {
			count = 0; // the original leaves count at 0 when the read fails
		}

		FunctionMessage message{}; // one object for the whole loop, as in the original; Load overwrites it
		auto* queue = reinterpret_cast<BSTCommonLLMessageQueue<FunctionMessage>*>(&funcMsgQueue);

		for (std::uint32_t i = 0; i < count && ok; ++i) {
			bool messageOk = true;
			ok = ReadFunctionMessage(message, a_wrapper, &messageOk);

			if (!ok || !messageOk) {
				FormatAndPostMessage("Failed to read function call/return message from save game", Severity::kError);
				*a_bLoadOk = false;
			} else {
				if (!queue->Push(&message)) {
					overflowFuncMsgs.push_back(message); // copy: IncRef on stack and funcQuery
				}
				uiWaitingFunctionMessages += 1; // success branch only
			}
		}
		return ok;
	}

	// sub_141278740 - reads the tasklet's resume reason, the last byte of a stack body; mirror of WriteCodeTasklet
	static bool ReadCodeTasklet(RE::BSScript::Internal::CodeTasklet* a_tasklet, BSStorage* a_storage)
	{
		std::uint8_t reason = 0; // stays 0 when the read fails
		const bool readOk = a_storage->ReadValue(reason) == BSStorageDefs::ErrorCode::kSuccess;
		a_tasklet->resumeReason = static_cast<RE::BSScript::Internal::CodeTasklet::ResumeReason>(reason); // stored even for an invalid byte, as in the original
		return readOk && reason < 6;
	}

	// sub_141245650 - reads a stack body: state, freeze state, return value, flags, type, next stack, callback record, frames, tasklet
	bool VirtualMachine::ReadStackBody(Stack* a_stack, LoadStorageWrapper* a_storage, bool* a_bOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto post = [&](const char* a_format, auto... a_args) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, a_args...);
			FormatAndPostMessage(message, Severity::kError);
		};
		const auto stackID = static_cast<std::uint32_t>(a_stack->stackID);

		// the original shares one byte between the state, freeze state and stack type, and stores each field unconditionally;
		// ReadValue only assigns on success, so a failed read leaves the previous value, as in the original
		std::uint8_t value = 0;
		bool ok = a_storage->ReadValue(value) == ErrorCode::kSuccess;
		a_stack->state = static_cast<Stack::State>(value);
		ok = ok && value < 9;

		if (ok) {
			ok = a_storage->ReadValue(value) == ErrorCode::kSuccess && value < 3;
		}
		a_stack->freezeState = static_cast<Stack::FreezeState>(value);

		if (ok) {
			ok = a_stack->returnValue.ReadFromStorage(a_storage, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), a_bOk);
		}

		std::uint8_t flags = 0;
		if (ok) {
			ok = a_storage->ReadValue(flags) == ErrorCode::kSuccess &&
			     a_storage->ReadValue(value) == ErrorCode::kSuccess && value < 3;
		}
		a_stack->stackType = static_cast<Stack::StackType>(value);

		if ((flags & 1) == 0) {
			a_stack->nextStack = nullptr;
		} else {
			std::uint32_t nextStackID = 0;
			ok = ok && a_storage->ReadValue(nextStackID) == ErrorCode::kSuccess;
			*a_bOk = GetStackByID(nextStackID, a_stack->nextStack) && *a_bOk; // runs even after failed reads, with id 0
		}

		ok = ok && stackCallbackSaveInterface->LoadCallback(a_storage, a_bOk, a_stack->callback); // slot 2

		std::uint32_t frameCount = 0;
		bool frameOk = ok && a_storage->ReadValue(frameCount) == ErrorCode::kSuccess; // frameCount stays 0 when the read fails

		std::uint32_t frameSize = 0; // keeps its previous value when a read fails, as in the original
		for (std::uint32_t i = 0; i < frameCount && frameOk; ++i) {
			frameOk = a_storage->ReadValue(frameSize) == ErrorCode::kSuccess;
			if (!frameOk) {
				post("Failed read frame %u size for stack %u from save game", i, stackID);
				continue;
			}

			frameOk = a_stack->PushBlankFrame(frameSize, true) == IMemoryPagePolicy::AllocationStatus::kSuccess;
			auto* top = a_stack->top;
			if (!frameOk || !top) {
				post("Failed to create and put frame %u data for stack %u", i, stackID); // a null top after a successful push does not stop the loop
				continue;
			}

			bool frameLoaded = true;
			BSTSmartPointer<Stack> stackRef(a_stack);
			frameOk = ReadStackFrame(top, a_storage, &stackRef, i, &frameLoaded);
			if (!frameOk || !frameLoaded) {
				post("Failed to load frame %u data for stack %u from save game", i, stackID);
				*a_bOk = false;
			}
		}

		if (frameOk && (flags & 2) != 0) {
			const bool created = CreateEmptyTasklet(a_stack, a_stack->owningTasklet); // IVMSaveLoadInterface slot 0x16
			if (!created || !a_stack->owningTasklet) {
				frameOk = false;
				post("Failed to create and set up tasklet for stack %u while loading from save game", stackID);
			} else {
				frameOk = ReadCodeTasklet(a_stack->owningTasklet.get(), a_storage);
			}
		}

		return frameOk;
	}

	// sub_141268e80 - section 3, part 6: the saved data of every running stack; mirror of WriteStacks
	bool VirtualMachine::ReadStacks(LoadStorageWrapper* a_storage, std::uint32_t a_stackCount, bool* a_bLoadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		const auto post = [&](const char* a_format, auto... a_args) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, a_args...);
			FormatAndPostMessage(message, Severity::kError);
		};

		bool ok = true;    // the stream is still in sync
		bool allOk = true; // every stack loaded
		BSScrapArray<VMStackID> failedStackIDs;

		for (std::uint32_t i = 0; i < a_stackCount && ok; ++i) {
			VMStackID stackID = 0;
			ok = a_storage->ReadValue(stackID) == ErrorCode::kSuccess;
			if (!ok) {
				FormatAndPostMessage("Unable to load stack ID from save game", Severity::kError); // allOk is NOT cleared, as in the original
				break;
			}

			BSTSmartPointer<Stack> stack;
			if (allRunningStacks.contains(stackID)) {
				stack = allRunningStacks.find(stackID)->second;
			}
			if (!stack) {
				post("Stack %u not found on load", static_cast<std::uint32_t>(stackID)); // the body is NOT skipped: the stream desyncs, as in the original
				allOk = false;
				continue;
			}

			bool stackOk = true;
			ok = ReadStackBody(stack.get(), a_storage, &stackOk);
			if (!ok || !stackOk) {
				post("Unable to load stack %u from save game", static_cast<std::uint32_t>(stackID));
				allOk = false;
				failedStackIDs.push_back(stackID);
			}
		}

		if (a_stackCount != 0 && !(ok && allOk)) {
			// stacks that were loaded half way, or that never got a tasklet, must not run: collect first, then discard
			std::vector<BSTSmartPointer<Stack> > discard;
			for (auto& [stackID, stack] : allRunningStacks) {
				if (!stack) {
					continue; // the original dereferences it without a check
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

		*a_bLoadOk = *a_bLoadOk && allOk;
		return ok;
	}


	// sub_141266030 - section 3, part 1: the attached objects, then the detached ones, then the function messages queued while they were created
	bool VirtualMachine::ReadObjectTable(LoadStorageWrapper* a_storage, SkyrimScript::SaveFileHandleReaderWriter* a_handleReaderWriter, std::uint32_t* a_objectCount, bool* a_bLoadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		using CallType = IFuncCallQuery::CallType;
		constexpr const char* kEntryReadFailed = "Unable to load object table entry from save game";

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);

		const auto post = [&](Severity a_severity, const char* a_format, auto... a_args) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, a_args...);
			FormatAndPostMessage(message, a_severity);
		};

		// the original's BSTScrapSet<Object*> (a scrap B-tree): objects the records resolved to that already existed; holds a reference to each
		std::unordered_map<Object*, BSTSmartPointer<Object> > reusedObjects;

		// Phase A: the attached objects
		bool ok = a_storage->ReadValue(*a_objectCount) == ErrorCode::kSuccess;

		{
			BSSpinLockGuard objectGuard(objectLock);
			if (objectTable.empty()) {
				objectTable.reserve(*a_objectCount); // sub_1412759a0
			}
		}

		for (std::uint32_t i = 0; ok && i < *a_objectCount; ++i) {
			VMHandle id = 0;
			BSFixedString className("");
			VMHandle gameHandle = handlePolicy->EmptyHandle();
			std::uint8_t diskLoaded = 0;

			if (!ReadVMHandle(a_storage, id) ||
			    !readableStringTable.ReadString(a_storage, className) ||
			    !a_handleReaderWriter->LoadHandle(a_storage, &gameHandle) ||
			    a_storage->ReadValue(diskLoaded) != ErrorCode::kSuccess) {
				ok = false;
				FormatAndPostMessage(kEntryReadFailed, Severity::kError);
				break;
			}

			BSTSmartPointer<Object> object;
			bool needsBinding = false;

			if (FindBoundObjectNoLock(gameHandle, className.c_str(), object, true)) {
				reusedObjects.emplace(object.get(), object);
			} else {
				const VMHandle movedFrom = handlePolicy->GetHandleScriptsMovedFrom(gameHandle);
				if (movedFrom != handlePolicy->EmptyHandle() && FindBoundObjectNoLock(movedFrom, className.c_str(), object, true)) {
					reusedObjects.emplace(object.get(), object);
					needsBinding = true;
				} else if (CreateObjectWithProperties(className, 0, object) && object) {
					needsBinding = true; // a new object is not part of the reused set
				}
			}

			if (needsBinding) {
				TLSTaskFlagGuard bindGuard(TLSTaskFlagGuard::unk18); // ObjectBindPolicy::HandleLoadedBinding_14122db40, folded
				HandleLoadedBinding(object, gameHandle, diskLoaded != 0);
			}

			if (!object) {
				post(Severity::kError, "Unable to re-create a %s object attached to", className.c_str()); // the original's format has no handle argument
				*a_bLoadOk = false;
				continue;
			}

			BSSpinLockGuard objectGuard(objectLock);
			const auto it = objectTable.find(id);
			if (it != objectTable.end() && it->second != nullptr) {
				post(Severity::kError, "Duplicate object handle 0x%X loaded from object handle table - second object ignored", static_cast<std::uint32_t>(id));
				*a_bLoadOk = false;
			} else {
				objectTable.insert_or_assign(id, object); // the engine's insert assigns, which also replaces a stored null
			}
		}

		// Phase B: the detached objects. Their count is added to the total the object data reader loops over
		if (ok) {
			std::uint32_t detachedCount = 0;
			ok = a_storage->ReadValue(detachedCount) == ErrorCode::kSuccess;
			*a_objectCount += detachedCount;

			for (std::uint32_t i = 0; ok && i < detachedCount; ++i) {
				VMHandle id = 0;
				BSFixedString className("");
				if (!ReadVMHandle(a_storage, id) || !readableStringTable.ReadString(a_storage, className)) {
					ok = false;
					FormatAndPostMessage(kEntryReadFailed, Severity::kError);
					break;
				}

				BSTSmartPointer<Object> object;
				if (!CreateDetachedObject(className, object) || !object) {
					post(Severity::kError, "Unable to re-create a %s object which is detached", className.c_str());
					*a_bLoadOk = false;
					continue;
				}

				BSSpinLockGuard objectGuard(objectLock);
				const auto it = objectTable.find(id);
				if (it == objectTable.end() || it->second == nullptr) {
					objectTable.insert_or_assign(id, object);
					continue;
				}

				// the id was already registered: if that object is attached to a game object, erase it from the attached scripts
				const BSTSmartPointer<Object> existing = it->second;
				bool forciblyDetached = false;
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
								forciblyDetached = true; // the original has no handle reset and no cleanup push here
								break;
							}
						}
					}
				}

				if (forciblyDetached) {
					objectTable.insert_or_assign(id, object); // the new detached object replaces the old attached one
					post(Severity::kWarning, "Object handle 0x%X is in the detached array but is already attached to a C object. Object has been forcibly detached.", static_cast<std::uint32_t>(id));
				} else {
					post(Severity::kError, "Duplicate object handle 0x%X loaded from object handle table (detached section) - second object ignored", static_cast<std::uint32_t>(id));
					*a_bLoadOk = false;
				}
			}
		}

		// Phase C (always runs): creating and binding objects queued function messages. Messages for objects that already existed are
		// dropped (their saved state replaces them), the rest are kept and queued again
		BSSpinLockGuard funcQueueGuard(funcQueueLock);

		std::vector<std::pair<BSTSmartPointer<Stack>, BSTSmartPointer<IFuncCallQuery> > > keptMessages;

		FunctionMessage message{};
		while (PopNextFunctionMessage(message)) {
			bool keep = false;
			if (message.funcQuery) {
				CallType callType = CallType::kMember;
				BSTSmartPointer<ObjectTypeInfo> typeInfo;
				BSFixedString name("");
				Variable self;
				BSScrapArray<Variable> args;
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
				*a_bLoadOk = false;
			}
		}

		return ok;
	}

	// sub_141267710 - section 3, part 2: the array table; every saved array is re-created empty at its saved length (ReadArrays fills the elements)
	bool VirtualMachine::ReadArrayTable(LoadStorageWrapper* a_storage, std::uint32_t* a_arrayCount, bool* a_bLoadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		constexpr const char* kEntryReadFailed = "Unable to load array table entry from save game";

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);

		const auto post = [&](const char* a_format, auto... a_args) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, a_args...);
			FormatAndPostMessage(message, Severity::kError);
		};

		bool ok = a_storage->ReadValue(*a_arrayCount) == ErrorCode::kSuccess;

		std::uint8_t kind = 0; // kept across records as in the original: a failed read leaves the previous record's value

		for (std::uint32_t i = 0; ok && i < *a_arrayCount; ++i) {
			VMHandle id = 0;
			bool recordRead = ReadVMHandle(a_storage, id) && a_storage->ReadValue(kind) == ErrorCode::kSuccess;

			std::uint32_t elementKind = kind;
			if (!(kind <= 5 || (kind >= 0xB && kind <= 0xF))) {
				post("Loaded invalid type %d for array 0x%X", static_cast<int>(kind), static_cast<std::uint32_t>(id));
				*a_bLoadOk = false;
				elementKind = 0;
			}

			BSFixedString className("");
			if (elementKind == 1) {
				recordRead = recordRead && readableStringTable.ReadString(a_storage, className);
			}

			std::uint32_t length = 0;
			if (!recordRead || a_storage->ReadValue(length) != ErrorCode::kSuccess) {
				ok = false;
				FormatAndPostMessage(kEntryReadFailed, Severity::kError);
				break;
			}

			TypeInfo elementType(static_cast<TypeInfo::RawType>(elementKind));
			bool classKnown = true;
			if (elementKind == 1) {
				BSTSmartPointer<ObjectTypeInfo> classType;
				classKnown = GetScriptObjectType1(className, classType) && classType;
				if (classKnown) {
					elementType = TypeInfo(classType->GetRawType());
				}
			}

			BSTSmartPointer<Array> array;
			if (!classKnown || !CreateArrayNoLock(elementType, length, array) || !array) {
				post("Unable to re-create array 0x%08X", static_cast<std::uint32_t>(id));
				*a_bLoadOk = false;
				continue;
			}

			BSSpinLockGuard objectGuard(objectLock);
			const auto it = arrayTable.find(id);
			if (it != arrayTable.end() && it->second != nullptr) {
				post("Duplicate array handle 0x%X loaded from object handle table - second object ignored", static_cast<std::uint32_t>(id));
				*a_bLoadOk = false;
			} else {
				arrayTable.insert_or_assign(id, array);
			}
		}

		return ok;
	}

	// sub_141267e30 - section 3, part 3: the stack table; stacks are created empty (ReadStacks fills them) and the stacks that existed before the load are put back
	bool VirtualMachine::ReadStackTable(LoadStorageWrapper* a_storage, std::uint32_t* a_stackCount, bool* a_bLoadOk)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		// the stacks running before the load: copy them (sub_14126b160 into a map sized for them), then empty the running table
		BSTHashMap<VMStackID, BSTSmartPointer<Stack> > existingStacks;
		existingStacks.reserve(allRunningStacks.size());
		for (const auto& [id, stack] : allRunningStacks) {
			existingStacks.emplace(id, stack);
		}
		allRunningStacks.clear();

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

		// nextStackID is replaced even when the count read after it fails
		bool ok = a_storage->ReadValue(nextStackID) == ErrorCode::kSuccess &&
		          a_storage->ReadValue(*a_stackCount) == ErrorCode::kSuccess;
		if (!ok) {
			FormatAndPostMessage("Unable to load basic stack information from save game", Severity::kError);
		}

		BSTSmartPointer<Stack> stack; // kept across records like the original: CreateStackImpl leaves it alone for an id already in use
		BSTSmartPointer<IStackCallbackFunctor> noCallback;

		for (std::uint32_t i = 0; ok && i < *a_stackCount; ++i) {
			VMStackID stackID = 0;
			std::uint8_t waitingOnLatent = 0;
			if (a_storage->ReadValue(stackID) != ErrorCode::kSuccess || a_storage->ReadValue(waitingOnLatent) != ErrorCode::kSuccess) {
				ok = false;
				FormatAndPostMessage("Unable to load stack table entry from save game", Severity::kError);
				break;
			}

			CreateStackImpl(stackID, Stack::StackType::kNormal, noCallback, stack);
			if (!stack) {
				char message[0x400];
				std::snprintf(message, sizeof(message), "Unable to recreate stack %u from save game", static_cast<unsigned>(stackID));
				FormatAndPostMessage(message, Severity::kError);
				*a_bLoadOk = false;
			} else if (waitingOnLatent != 0) {
				waitingLatentReturns.insert_or_assign(stack->stackID, stack); // original insert 0x126D550: assumed to assign
			}
		}

		// the stacks that were already running: keep them under their id, or renumber them when a loaded stack took it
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

	// sub_141233d40 - Object::Load: one object's body. A null object still consumes the whole record
	bool VirtualMachine::ReadObjectBody(Object* a_object, LoadStorageWrapper* a_storage, bool* a_bObjectOk, VMStackID* a_ownerStackID)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;
		constexpr std::uint32_t kSkipped = 0xFFFFFFFF;

		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);

		const auto post = [&](Severity a_severity, const char* a_format, auto... a_args) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, a_args...);
			FormatAndPostMessage(message, a_severity);
		};
		const auto handleText = [&]() {
			BSFixedString text("");
			handlePolicy->ConvertHandleToString(a_object->GetHandle(), text);
			return text;
		};

		// flags: 0x01 constructed, 0x02 valid, 0x04 has an owning stack, 0x08 initialized, 0x10 pending reset
		std::uint8_t flags = 0;
		const bool flagsRead = a_storage->ReadValue(flags) == ErrorCode::kSuccess;
		if (a_object) {
			a_object->constructed = (flags & 0x01) != 0;
			a_object->valid = (flags & 0x02) != 0;
			a_object->initialized = (flags & 0x08) != 0;
		}

		BSFixedString state("");
		std::uint32_t remainingProps = 0;
		bool headerOk = flagsRead && readableStringTable.ReadString(a_storage, state) &&
		                a_storage->ReadValue(remainingProps) == ErrorCode::kSuccess;
		if (a_object) {
			a_object->currentState = state;
			a_object->remainingPropsToInit = remainingProps;
		}

		*a_ownerStackID = 0;
		bool ownerOk = true;
		if (flags & 0x04) {
			headerOk = headerOk && a_storage->ReadValue(*a_ownerStackID) == ErrorCode::kSuccess;
			if (a_object) {
				BSTSmartPointer<Stack> owner;
				ownerOk = GetStackByID(*a_ownerStackID, owner);
				if (owner) {
					a_object->owningStack = reinterpret_cast<std::uintptr_t>(owner.get()); // a plain store: the pending reset bit starts clear
					owner->IncRef();
				}
			}
		}

		if ((flags & 0x10) && a_object) {
			a_object->LockPendingReset();
		}

		if (a_object && (!headerOk || !ownerOk)) {
			post(Severity::kError, "Failed to read basic script data for %s attached to %s", a_object->type->name.c_str(), handleText().c_str());
		}

		*a_bObjectOk = *a_bObjectOk && ownerOk;

		const std::uint32_t actualVariableCount = a_object ? a_object->type->GetTotalNumVariables() : 0;

		std::uint32_t savedVariableCount = 0;
		if (!headerOk || a_storage->ReadValue(savedVariableCount) != ErrorCode::kSuccess) {
			if (a_object) {
				post(Severity::kError, "Failed to read variable count for script %s attached to %s from save", a_object->type->name.c_str(), handleText().c_str());
			}
			return false;
		}

		// saved variable i -> variable index in the actual object, from the type table the load built
		BSScrapArray<std::uint32_t> variableMap;
		bool hasVariableMap = false;
		if (a_object) {
			hasVariableMap = GetSavedVariableMap(a_object->type->name, variableMap); // CALL(0x1252C00, bool, ReadableTypeTable**, const BSFixedString*, BSScrapArray<std::uint32_t>*)(GetReadableTypeTable(), &a_object->type->name, &variableMap);  // sub_141252c00, unseen
			if (!hasVariableMap) {
				post(Severity::kWarning, "Could not find type %s in the type table in save", a_object->type->name.c_str());
			}
		}

		bool ok = true;
		for (std::uint32_t i = 0; i < savedVariableCount; ++i) {
			Variable variable;
			ok = variable.ReadFromStorage(a_storage, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this), a_bObjectOk); // CALL(0x1236490, bool, Variable*, BSStorage*, IVMSaveLoadInterface*, VirtualMachine*, bool*)(&variable, a_storage, this, this, a_bObjectOk);  // Variable::Load, unseen

			if (a_object && hasVariableMap) {
				if (!ok) {
					post(Severity::kError, "Failed to read variable data for variable %u on script %s attached to  from save", i, a_object->type->name.c_str()); // the original's format has no handle argument
				} else if (i < variableMap.size() && variableMap[i] != kSkipped) {
					if (variableMap[i] >= actualVariableCount) {
						post(Severity::kWarning, "Variable index %u from variable index table on script %s loaded from save is out of range. Variable NOT loaded.", variableMap[i], a_object->type->name.c_str());
					} else {
						a_object->variables[variableMap[i]] = variable;
					}
				}
			}

			if (!ok) {
				break;
			}
		}

		return ok;
	}

	// sub_141268780 - section 3, part 4: the object data (variables) of every attached script, then of every detached object
	bool VirtualMachine::ReadObjects(LoadStorageWrapper* a_storage, std::uint32_t a_objectCount, bool* a_bLoadOk, std::set<VMStackID>& a_pendingResetOwners)
	{
		TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk16);
		BSSpinLockGuard objectGuard(objectLock); // held for the whole loop: Object::Load runs under it

		const auto post = [&](const char* a_format, VMHandle a_id) {
			char message[0x400];
			std::snprintf(message, sizeof(message), a_format, static_cast<std::uint32_t>(a_id));
			FormatAndPostMessage(message, Severity::kError);
		};

		bool ok = true;
		for (std::uint32_t i = 0; ok && i < a_objectCount; ++i) {
			VMHandle id = 0;
			if (!ReadVMHandle(a_storage, id)) {
				ok = false;
				FormatAndPostMessage("Unable to load object handle from save game", Severity::kError);
				break;
			}

			BSTSmartPointer<Object> object;
			if (const auto it = objectTable.find(id); it != objectTable.end()) {
				object = it->second; // may be null
			}

			bool objectOk = true;
			VMStackID ownerStackID = 0;
			// Object::Load_141233d40 - unseen; with a null object it must still consume the record
			ok = ReadObjectBody(object.get(), a_storage, &objectOk, &ownerStackID); // CALL(0x1233D40, bool, Object*, LoadStorageWrapper*, IVMSaveLoadInterface*, VirtualMachine*, bool*, VMStackID*)(object.get(), a_storage, this, this, &objectOk, &ownerStackID);

			if (!object) {
				post("Object 0x%X not found on load", id);
				*a_bLoadOk = false;
			} else if (!ok || !objectOk) {
				post("Unable to load object 0x%X from save game", id);
				*a_bLoadOk = false;
			} else if (object->GetOwningStack() != nullptr && object->IsPendingReset()) {
				a_pendingResetOwners.insert(ownerStackID); // SetAtImpl_141276d30
			}
		}

		return ok;
	}

	// the frame teardown of a stack that must not run: unlock the objects its frames hold, pop the frames, forget the stack
	void VirtualMachine::DiscardRunningStack(const BSTSmartPointer<Stack>& a_stack)
	{
		if (!a_stack) {
			return;
		}
		for (auto* frame = a_stack->top; frame != nullptr;) {
			if (frame->self.IsObject() && frame->self.GetObject() != nullptr) {
				frame->self.GetObject()->UnlockFromStack(a_stack.get());
			}
			frame = frame->previousFrame; // read before the pop frees the frame
			a_stack->PopFrame();
		}
		allRunningStacks.erase(a_stack->stackID); // sub_14126acb0
	}

	// sub_141252c00 - the list that maps every saved variable of a type (its own and its ancestors') to a variable index in the actual object
	bool VirtualMachine::GetSavedVariableMap(const BSFixedString& a_typeName, BSScrapArray<std::uint32_t>& a_out)
	{
		if (readableTypeTable == nullptr) {
			return false;
		}

		const auto find = [&](const BSFixedString& a_name) -> BSTSmartPointer<ReadableTypeInfo> {
			const auto it = readableTypeTable->find(a_name);
			return it != readableTypeTable->end() ? it->second : nullptr;
		};

		BSTSmartPointer<ReadableTypeInfo> node = find(a_typeName);
		if (!node) {
			return false;
		}

		// walk up the saved parent chain, counting the saved variables of every type on the way
		std::uint32_t total = 0;
		for (std::size_t hops = 0;; ++hops) {
			total += node->variableMap.size();
			if (node->parentName.empty()) {
				// original: parentName == QEmptyString
				break;
			}

			node = find(node->parentName);
			if (!node || hops > readableTypeTable->size()) {
				// the hop limit stops a parent loop, which would never end in the original
				return false;
			}
		}

		a_out.clear();
		if (total == 0) {
			a_out.shrink_to_fit();
			return true;
		}

		a_out.reserve(total); // sub_141255810: capacity only
		return FillSavedVariableMap(a_typeName, a_out);
	}

	// sub_141252ee0 - appends the saved variable lists of a type's hierarchy to a_out, the root's first
	bool VirtualMachine::FillSavedVariableMap(const BSFixedString& a_typeName, BSScrapArray<std::uint32_t>& a_out, std::size_t a_depth)
	{
		if (readableTypeTable == nullptr) {
			return false;
		}

		const auto it = readableTypeTable->find(a_typeName);
		if (it == readableTypeTable->end() || !it->second) {
			return false;
		}

		const BSTSmartPointer<ReadableTypeInfo> node = it->second;
		if (!node->parentName.empty()) {
			// original: parentName != QEmptyString
			if (a_depth > readableTypeTable->size() || !FillSavedVariableMap(node->parentName, a_out, a_depth + 1)) {
				return false;
			}
		}

		// sub_141253e90: append this level's list
		a_out.reserve(a_out.size() + node->variableMap.size());
		for (const std::uint32_t index : node->variableMap) {
			a_out.push_back(index);
		}
		return true;
	}

	BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo> >* VirtualMachine::GetOrCreateWritableTypeTable()
	{
		using TypeTable = BSTScrapHashMap<BSFixedString, BSTSmartPointer<ObjectTypeInfo> >;
		static_assert(sizeof(TypeTable) == 0x30);

		if (writeableTypeTable != nullptr) {
			return writeableTypeTable;
		}

		// original layout: an 8-byte prefix holding the ScrapHeap* (the game's Clear reads it back to free the block), then the map
		auto* heap = MemoryManager::GetSingleton()->GetThreadScrapHeap();
		auto* block = static_cast<std::byte*>(heap->Allocate(0x38, 0x8));
		*reinterpret_cast<ScrapHeap**>(block) = heap;

		writeableTypeTable = std::construct_at(reinterpret_cast<TypeTable*>(block + 8));
		return writeableTypeTable;
	}

	// sub_141264d30 - creates the object of a detached object record: not bound to anything, queued for cleanup like every detached object
	bool VirtualMachine::CreateDetachedObject(const BSFixedString& a_className, BSTSmartPointer<Object>& a_objPtr)
	{
		TLSTaskFlagGuard guard(TLSTaskFlagGuard::unk16);

		a_objPtr = nullptr;

		BSTSmartPointer<ObjectTypeInfo> type = nullptr;
		if (!GetScriptObjectType1(a_className, type)) {
			return false;
		}

		a_objPtr = BSTSmartPointer(new(type->GetTotalNumVariables()) Object(type, handlePolicy, 0));
		objectsAwaitingCleanup.push_back(a_objPtr);
		a_objPtr->Initialize();
		return true;
	}
}