#include "Array.h"

#include "Variable.h"
#include "WritableStringTable.h"
#include "reference/TLSTaskFlagGuard.h"

namespace Source::Storage::BSScript
{
	void Array::RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable)
	{
		// The original normalizes class types to kObject / kObjectArray first, so only a class element type (without the array bit) registers its name
		const auto& elementType = type_info();
		if (elementType.IsObject()) {
			As<WritableStringTable>(a_stringTable).RegisterString(elementType.GetTypeInfo()->name);
		}

		for (auto& element : *this) {
			As<Variable>(element).RegisterStrings(a_stringTable);
		}
	}

	bool Array::WriteInfo(const SaveContext& a_context, RE::BSScript::Array* a_array)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		RE::BSFixedString className("");
		std::uint64_t     id = 0;
		std::uint8_t      kind = 0;
		std::uint32_t     length = 0;
		if (a_array) {
			id = a_context.saveInterface->GetArraySaveID(a_array);
			const auto& elementType = a_array->type_info();
			kind = static_cast<std::uint8_t>(elementType.GetUnmangledRawType());
			if (elementType.IsObject()) {
				className = elementType.GetTypeInfo()->name;
			}
			length = a_array->size();
		}

		bool ok = a_context.storage->WriteValue(id) == ErrorCode::kSuccess && a_context.storage->WriteValue(kind) == ErrorCode::kSuccess;
		if (kind == static_cast<std::uint8_t>(RE::BSScript::TypeInfo::RawType::kObject)) {
			ok = ok && As<WritableStringTable>(*a_context.stringTable).WriteIndex(a_context.storage, className);
		}
		ok = ok && a_context.storage->WriteValue(length) == ErrorCode::kSuccess;

		if (!ok) {
			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write array table entry for array 0x%X to save game", static_cast<unsigned>(id));
			PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
		}
		return ok;
	}

	bool Array::Write(const SaveContext& a_context, RE::BSScript::Array* a_array)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		if (!a_array) {
			// A null array has no body
			const bool ok = a_context.storage->WriteValue<std::uint32_t>(0) == ErrorCode::kSuccess;
			PostSaveMessage(a_context,
				ok ? "Null array written to save game" : "Failed to write Null array to save game",
				ok ? RE::BSScript::ErrorLogger::Severity::kWarning : RE::BSScript::ErrorLogger::Severity::kError);
			return ok;
		}

		const std::uint64_t id = a_context.saveInterface->GetArraySaveID(a_array);
		bool                ok = a_context.storage->WriteValue(id) == ErrorCode::kSuccess;

		// The elements
		for (std::uint32_t i = 0; ok && i < a_array->size(); ++i) {
			if (!As<Variable>((*a_array)[i]).Write(a_context)) {
				char message[0x400];
				std::snprintf(message, sizeof(message), "Failed to write element %u on array 0x%X to save game", i, static_cast<unsigned>(id));
				PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
				ok = false;
			}
		}

		if (!ok) {
			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write array 0x%08X to save game", static_cast<unsigned>(id));
			PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
		}
		return ok;
	}
}
