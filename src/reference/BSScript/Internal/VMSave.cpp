#include "VirtualMachine.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Util.h"

// TODO: Sort functions and continue moving statics into appropriate places

#undef GetObject

namespace Source::BSScript::Internal
{

	// closure state of sub_141277a40, layout must match until that function is ported
	struct ObjectWriteContext
	{
		BSStorage* storage;                  // 00
		IObjectHandlePolicy* handlePolicy;   // 08
		IVMSaveLoadInterface* saveInterface; // 10
		VirtualMachine* vm;                  // 18
		VMHandle handle;                     // 20
		bool ok;                             // 28
	};

	static_assert(sizeof(ObjectWriteContext) == 0x30);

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
	static void RegisterStackFrameStrings(StackFrame* a_frame, IVMSaveLoadInterface* a_saveInterface)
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
		if (a_frame->owningFunction->BuildUnlinkedFunction(&a_frame->owningObjectType, &unlinked)) {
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

		const bool ok = a_wrapper->WriteValue(a_stack->stackID) == ErrorCode::kSuccess && a_stack->SaveToStorage(a_wrapper, this, stackCallbackSaveInterface); // CALL(0x1244FC0, bool, Stack*, BSStorage*, IVMSaveLoadInterface*, VirtualMachine*, IStackCallbackSaveInterface*)(a_stack, a_wrapper, this, this, stackCallbackSaveInterface);  // sub_141244fc0
		if (!ok) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write stack %u to save game", static_cast<unsigned>(a_stackID));
			FormatAndPostMessage(message, Severity::kError);
		}
		return ok;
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
				stringTableLocal->RegisterWritableString(a_name);
				stringTableLocal->RegisterWritableString(a_type.TypeAsString());
				return true; // TODO: Should be kContinue over bool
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
	static void RegisterStackStrings(Stack* a_stack, IVMSaveLoadInterface* a_saveInterface)
	{
		RegisterVariableStrings(a_stack->returnValue, a_saveInterface); // sub_141236000

		for (auto* frame = a_stack->top; frame != nullptr; frame = frame->previousFrame) {
			RegisterStackFrameStrings(frame, a_saveInterface); // CALL(0x1242CD0, void, StackFrame*, IVMSaveLoadInterface*, VirtualMachine*)(frame, a_saveInterface, a_vm);  // sub_141242cd0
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


	// the closure state sub_141254d70 receives, layout must match the original
	struct WriteContext
	{
		BSStorage* storage;               // 00
		WritableStringTable* stringTable; // 08
		bool ok;                          // 10
		std::int32_t unk;                 // 14
	};

	static_assert(sizeof(WriteContext) == 0x18);

	// sub_141254f50
	static bool WriteVariableInfo(WriteContext* a_context, const BSFixedString& a_name, const TypeInfo& a_type)
	{
		++a_context->unk;
		a_context->ok = a_context->ok && a_context->stringTable->WriteStringIndex(a_context->storage, a_name);
		a_context->ok = a_context->ok && a_context->stringTable->WriteStringIndex(a_context->storage, a_type.TypeAsString());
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
		for (auto& message : funcMsgQueue.Locked()) {
			ok = message.SaveToStorage(a_wrapper, this);
			if (!ok) {
				break;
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

		// both lists share one shape: an u32 count (ring buffer entries + overflow), then the ring buffer entries, then the overflow entries
		const auto writeList = [&](SuspendQueue* a_queue, BSTArray<SuspendedStack>* a_overflow) {
			if (a_wrapper->WriteValue(static_cast<std::uint32_t>(a_queue->size() + a_overflow->size())) != ErrorCode::kSuccess) {
				return false;
			}

			for (auto& suspendedStack : a_queue->Locked()) {
				if (!writeEntry(suspendedStack)) {
					break;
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

	// TODO: Unsure whether this belongs in saving or loading
	void VirtualMachine::MarkSaveInvalid(BSStorage* a_storage)
	{
		a_storage->WriteValue(std::uint16_t{ 0xFFFF });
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
					RegisterStackStrings(stack.get(), saveInterface); // CALL(0x1244F60, void, Stack*, IVMSaveLoadInterface*, VirtualMachine*)(stack.get(), saveInterface, this);  // sub_141244f60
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

			for (auto& message : funcMsgQueue.Locked()) {
				visitFuncQuery(message.funcQuery); // every message, no type filter
			}

			for (auto& message : overflowFuncMsgs) {
				visitFuncQuery(message.funcQuery);
			}
		}

		{
			BSSpinLockGuard suspendGuard(suspendQueueLock);

			const auto visitSuspendQueue = [&](SuspendQueue& a_queue, BSTArray<SuspendedStack>& a_overflow) {
				for (auto& suspended : a_queue.Locked()) {
					visitFuncQuery(suspended.funcCallQuery);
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

	std::uint64_t VirtualMachine::GetObjectSaveID(Object* a_obj) { return reinterpret_cast<std::uint64_t>(a_obj); }
	std::uint64_t VirtualMachine::GetArraySaveID(Array* a_array) { return reinterpret_cast<std::uint64_t>(a_array); }

	// sub_141277a40 - writes one object record: its save id, then its body; a null object gets the null record
	static void WriteObject(ObjectWriteContext* a_context, Object* a_object)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		if (!a_object) {
			bool ok = a_context->ok && a_context->storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess;
			ok = ok && Object::SaveNullObject(a_context->storage, a_context->saveInterface); // CALL(0x1233B70, bool, BSStorage*, IVMSaveLoadInterface*)(a_context->storage, a_context->saveInterface);  // sub_141233b70
			a_context->ok = ok;
			a_context->vm->FormatAndPostMessage(
				ok ? "Null object written to save game" : "Failed to write Null object to save game",
				ok ? ErrorLogger::Severity::kWarning : ErrorLogger::Severity::kError);
			return;
		}

		const std::uint64_t id = a_context->saveInterface->GetObjectSaveID(a_object);
		bool ok = a_context->ok && a_context->storage->WriteValue(id) == ErrorCode::kSuccess;              // sub_140c38a90
		ok = ok && a_object->SaveToStorage(a_context->storage, a_context->saveInterface, reinterpret_cast<RE::BSScript::IVirtualMachine*>(a_context->vm)); // CALL(0x1233830, bool, Object*, BSStorage*, IVMSaveLoadInterface*, VirtualMachine*)(a_object, a_context->storage, a_context->saveInterface, a_context->vm);  // sub_141233830, the object body
		a_context->ok = ok;

		if (!ok) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

			BSFixedString typeName("<unknown>");
			if (const BSTSmartPointer<ObjectTypeInfo> type = a_object->type) {
				typeName = type->name;
			}
			BSFixedString handleName;
			a_context->handlePolicy->ConvertHandleToString(a_context->handle, handleName);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write script %s attached to %s to save game", typeName.c_str(), handleName.c_str());
			a_context->vm->FormatAndPostMessage(message, ErrorLogger::Severity::kError);
		}
	}


	// sub_141268570 - section 3, part 4: object data (variables) of every attached script, then of every detached object
	bool VirtualMachine::WriteObjects(SaveStorageWrapper* a_wrapper)
	{
		const auto fail = [this] {
			FormatAndPostMessage("Unable to write objects to save game", Severity::kError);
			return false;
		};

		bool ok = true;
		for (auto& [handle, scripts] : attachedScripts) {
			ObjectWriteContext context{ a_wrapper, handlePolicy, this, this, handle, true };
			for (auto& script : scripts) {
				WriteObject(&context, script.get()); // CALL(0x1277A40, void, ObjectWriteContext*, Object*)(&context, script.get());  // sub_141277a40, get() strips the flag bit
				if (!context.ok) {
					break;
				}
			}

			ok = ok && context.ok;
			if (!ok) {
				break;
			}
		}
		if (!ok) {
			return fail();
		}

		ObjectWriteContext detachedContext{ a_wrapper, handlePolicy, this, this, handlePolicy->EmptyHandle(), true };
		for (auto& object : objectsAwaitingCleanup) {
			WriteObject(&detachedContext, object.get()); // CALL(0x1277A40, void, ObjectWriteContext*, Object*)(&detachedContext, object.get());
			if (!detachedContext.ok) {
				return fail();
			}
		}
		return true;
	}

		// sub_14126b510 body - writes one ArrayInfo record: save id, element kind, element class name (object arrays only), length
	bool VirtualMachine::WriteArrayInfo(SaveStorageWrapper* a_wrapper, Array* a_array)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		BSFixedString className("");
		std::uint64_t id = 0;
		std::uint8_t kind = 0;
		std::uint32_t length = 0;
		if (a_array) {
			id = GetArraySaveID(a_array);
			const auto& elementType = a_array->type_info();
			kind = static_cast<std::uint8_t>(elementType.GetUnmangledRawType());
			if (elementType.IsObject()) {
				className = elementType.GetTypeInfo()->name;
			}
			length = a_array->size();
		}

		bool ok = a_wrapper->WriteValue(id) == ErrorCode::kSuccess && a_wrapper->WriteValue(kind) == ErrorCode::kSuccess;
		if (kind == 1) {
			ok = ok && GetWritableStringTable()->WriteStringIndex(a_wrapper, className);
		}
		ok = ok && a_wrapper->WriteValue(length) == ErrorCode::kSuccess;

		if (!ok) {
			TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write array table entry for array 0x%X to save game", static_cast<unsigned>(id));
			FormatAndPostMessage(message, Severity::kError);
		}
		return ok;
	}

	// sub_141267620 - section 3, part 2: the array table (count, then one record per array)
	bool VirtualMachine::WriteArrayTable(SaveStorageWrapper* a_wrapper)
	{
		const auto fail = [this] {
			FormatAndPostMessage("Unable to write array table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(arrayCount) != BSStorageDefs::ErrorCode::kSuccess) {
			// inlined Write<u32>
			return fail();
		}

		for (auto& array : arrays) {
			if (!WriteArrayInfo(a_wrapper, array.get())) {
				return fail();
			}
		}
		return true;
	}

	// sub_141267cc0 + sub_141270960 - section 3, part 3: the stack table (next stack id, count, then [stack id][waiting on latent] per running stack)
	bool VirtualMachine::WriteStackTable(SaveStorageWrapper* a_wrapper)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		const auto fail = [this] {
			FormatAndPostMessage("Unable to write stack table to save game", Severity::kError);
			return false;
		};

		if (a_wrapper->WriteValue(nextStackID) != ErrorCode::kSuccess) {
			// inlined Write<u32>
			return fail();
		}
		if (a_wrapper->WriteValue(allRunningStacks.size()) != ErrorCode::kSuccess) {
			// sub_1402a5010
			return fail();
		}

		for (const auto& [stackID, stack] : allRunningStacks) {
			bool ok = a_wrapper->WriteValue(stackID) == ErrorCode::kSuccess; // the id (u32)
			ok = ok && a_wrapper->WriteValue(static_cast<std::uint8_t>(IsWaitingOnLatent(stackID) ? 1 : 0)) == ErrorCode::kSuccess;
			if (!ok) {
				TLSTaskFlagGuard taskGuard(TLSTaskFlagGuard::unk14);

				char message[0x400];
				std::snprintf(message, sizeof(message), "Failed to write stack table entry for stack %u to save game", static_cast<unsigned>(stackID));
				FormatAndPostMessage(message, Severity::kError);
				return fail(); // the original posts the entry message, then the table message
			}
		}
		return true;
	}

	// sub_14126b8b0 body - writes one array record: save id then body; a null array gets the null record
	// sub_14126b8b0 body + sub_141242130 - writes one array record: save id then its elements; a null array gets the null record
	bool VirtualMachine::WriteArray(SaveStorageWrapper* a_wrapper, Array* a_array)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		if (!a_array) {
			const bool ok = a_wrapper->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess; // sub_141242200 is just `return 1`, a null array has no body
			FormatAndPostMessage(
				ok ? "Null array written to save game" : "Failed to write Null array to save game",
				ok ? Severity::kWarning : Severity::kError);
			return ok;
		}

		return a_array->SaveToStorage(a_wrapper, this, reinterpret_cast<RE::BSScript::IVirtualMachine*>(this));
	}

	// sub_141268a70 - section 3, part 5: the element data of every array
	bool VirtualMachine::WriteArrays(SaveStorageWrapper* a_wrapper)
	{
		for (auto& array : arrays) {
			if (!WriteArray(a_wrapper, array.get())) {
				FormatAndPostMessage("Unable to write arrays to save game", Severity::kError);
				return false;
			}
		}
		return true;
	}

	// sub_141268d80 - section 3, part 6: the saved data of every running stack
	bool VirtualMachine::WriteStacks(SaveStorageWrapper* a_wrapper)
	{
		for (auto& [stackID, stack] : allRunningStacks) {
			if (!WriteStack(a_wrapper, stackID, stack.get())) {
				FormatAndPostMessage("Unable to write stacks to save game", Severity::kError);
				return false;
			}
		}
		return true;
	}
}