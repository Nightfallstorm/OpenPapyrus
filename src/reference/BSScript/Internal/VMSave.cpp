#include "VirtualMachine.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Util.h"

// TODO: Sort functions and continue moving statics into appropriate places

#undef GetObject

namespace
{


	// sub_1412453e0 - writes the body of a null stack: zero version bytes, a None return value, zero flags, an empty callback record and no frames
	bool WriteNullStackBody(RE::BSStorage* a_storage, RE::BSScript::IVMSaveLoadInterface* a_saveInterface, RE::BSScript::IStackCallbackSaveInterface* a_callbackSaveInterface)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		const bool ok = a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess &&
						a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess &&
						RE::BSScript::Variable().SaveToStorage(a_storage, a_saveInterface) &&
						a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess &&
						a_storage->WriteValue(std::uint8_t{ 0 }) == ErrorCode::kSuccess;
		if (!ok) {
			return false;
		}

		RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> noFunctor = nullptr;
		return a_callbackSaveInterface->SaveCallback(a_storage, noFunctor) &&    // IStackCallbackSaveInterface slot 2
			   a_storage->WriteValue(std::uint32_t{ 0 }) == ErrorCode::kSuccess; // frame count
	}
}

namespace Source::BSScript::Internal
{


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

		if (writeableTypeTable.typeTable != nullptr) {
			return writeableTypeTable.typeTable;
		}

		// original layout: an 8-byte prefix holding the ScrapHeap* (the game's Clear reads it back to free the block), then the map
		auto* heap = MemoryManager::GetSingleton()->GetThreadScrapHeap();
		auto* block = static_cast<std::byte*>(heap->Allocate(0x38, 0x8));
		*reinterpret_cast<ScrapHeap**>(block) = heap;

		writeableTypeTable.typeTable = std::construct_at(reinterpret_cast<TypeTable*>(block + 8));
		return writeableTypeTable.typeTable;
	}



	// sub_14126b510 body - writes one ArrayInfo record: save id, element kind, element class name (object arrays only), length
	bool VirtualMachine::WriteArrayInfo(SaveStorageWrapper* a_wrapper, Array* a_array)
	{
		using ErrorCode = BSStorageDefs::ErrorCode;

		BSFixedString className("");
		std::uint64_t id = 0;
		std::uint8_t  kind = 0;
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


}