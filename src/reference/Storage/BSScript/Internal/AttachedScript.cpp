#include "AttachedScript.h"

#include "reference/Storage/BSScript/WritableStringTable.h"
#include "reference/Storage/BSScript/ReadableStringTable.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Internal/VirtualMachine.h"

namespace Source::Storage::BSScript::Internal
{
	bool AttachedScript::Write(const SaveContext& a_context, RE::SkyrimScript::SaveFileHandleReaderWriter* a_handleWriter, RE::VMHandle a_handle)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		RE::BSFixedString scriptName("");
		std::uint8_t      diskLoaded = 0;
		std::uint64_t     objectID = 0;
		if (auto* object = get()) {  // get() strips the DiskLoaded flag
			objectID = a_context.saveInterface->GetObjectSaveID(object);
			diskLoaded = DiskLoaded() ? 1 : 0;
			if (const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> type = object->type) {
				scriptName = type->name;
			}
		}

		const bool ok = a_context.storage->WriteValue(objectID) == ErrorCode::kSuccess &&
		                As<WritableStringTable>(*a_context.stringTable).WriteIndex(a_context.storage, scriptName) &&
		                a_handleWriter->SaveHandle(a_context.storage, a_handle) &&
		                a_context.storage->WriteValue(diskLoaded) == ErrorCode::kSuccess;
		if (!ok) {
			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

			RE::BSFixedString handleName;
			a_context.handlePolicy->ConvertHandleToString(a_handle, handleName);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write object table entry for script %s attached to %s to save game", scriptName.c_str(), handleName.c_str());
			PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
		}
		return ok;
	}

	bool AttachedScript::ReadTableEntry(const LoadContext& a_context, RE::SkyrimScript::SaveFileHandleReaderWriter* a_handleReader, TableEntry& a_out)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		a_out = TableEntry{};
		a_out.gameHandle = a_context.handlePolicy->EmptyHandle();

		const bool ok = a_context.vm->ReadVMHandle(a_context.storage, a_out.id) &&
		                As<ReadableStringTable>(*a_context.stringTable).ReadString(a_context.storage, a_out.className) &&
		                a_handleReader->LoadHandle(a_context.storage, &a_out.gameHandle) &&
		                a_context.storage->ReadValue(a_out.diskLoaded) == ErrorCode::kSuccess;
		if (!ok) {
			PostLoadMessage(a_context, "Unable to load object table entry from save game", RE::BSScript::ErrorLogger::Severity::kError);
		}
		return ok;
	}
}
