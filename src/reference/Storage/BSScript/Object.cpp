#include "Object.h"

#include "Variable.h"
#include "WritableStringTable.h"
#include "WritableTypeTable.h"
#include "reference/TLSTaskFlagGuard.h"

namespace Source::Storage::BSScript
{
	void Object::RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable, RE::BSScript::WritableTypeTable& a_typeTable)
	{
		As<WritableStringTable>(a_stringTable).RegisterString(currentState);

		As<WritableTypeTable>(a_typeTable).RegisterType(a_stringTable, type);

		// Only a constructed object has its member variables
		if (!IsConstructed()) {
			return;
		}

		const auto count = type->GetTotalNumVariables();
		for (std::uint32_t i = 0; i < count; ++i) {
			As<Variable>(variables[i]).RegisterStrings(a_stringTable);
		}
	}

	bool Object::Write(const SaveContext& a_context, RE::VMHandle a_handle, RE::BSScript::Object* a_object)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		if (!a_object) {
			const bool ok = a_context.storage->WriteValue<std::uint32_t>(0) == ErrorCode::kSuccess && WriteNullBody(a_context);
			PostSaveMessage(a_context,
				ok ? "Null object written to save game" : "Failed to write Null object to save game",
				ok ? RE::BSScript::ErrorLogger::Severity::kWarning : RE::BSScript::ErrorLogger::Severity::kError);
			return ok;
		}

		auto&               object = As<Object>(*a_object);
		const std::uint64_t id = a_context.saveInterface->GetObjectSaveID(a_object);
		const bool          ok = a_context.storage->WriteValue(id) == ErrorCode::kSuccess && object.WriteBody(a_context);
		if (!ok) {
			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

			RE::BSFixedString typeName("<unknown>");
			if (const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectType = a_object->type) {
				typeName = objectType->name;
			}
			RE::BSFixedString handleName;
			a_context.handlePolicy->ConvertHandleToString(a_handle, handleName);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write script %s attached to %s to save game", typeName.c_str(), handleName.c_str());
			PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
		}
		return ok;
	}

	bool Object::WriteDetached(const SaveContext& a_context, RE::BSScript::Object* a_object)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		RE::BSFixedString scriptName("");
		std::uint64_t     saveID = 0;
		if (a_object) {
			saveID = a_context.saveInterface->GetObjectSaveID(a_object);
			if (const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> objectType = a_object->type) {
				scriptName = objectType->name;
			}
		}

		const bool ok = a_context.storage->WriteValue(saveID) == ErrorCode::kSuccess && As<WritableStringTable>(*a_context.stringTable).WriteIndex(a_context.storage, scriptName);
		if (!ok) {
			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write detached object table entry for script %s to save game", scriptName.c_str());
			PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
		}
		return ok;
	}

	bool Object::WriteQueuedUnbind(const SaveContext& a_context, RE::BSScript::Object* a_object, std::uint32_t a_refCount)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		return a_context.storage->WriteValue<std::uint64_t>(a_context.saveInterface->GetObjectSaveID(a_object)) == ErrorCode::kSuccess &&
		       a_context.storage->WriteValue(a_refCount) == ErrorCode::kSuccess;
	}

	bool Object::WriteNullBody(const SaveContext& a_context)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		return a_context.storage->WriteValue<std::uint8_t>(0) == ErrorCode::kSuccess &&
		       As<WritableStringTable>(*a_context.stringTable).WriteIndex(a_context.storage, RE::BSFixedString("")) &&
		       a_context.storage->WriteValue<std::uint32_t>(0) == ErrorCode::kSuccess &&
		       a_context.storage->WriteValue<std::uint32_t>(0) == ErrorCode::kSuccess &&
		       a_context.storage->WriteValue<std::uint32_t>(0) == ErrorCode::kSuccess;
	}

	bool Object::WriteBody(const SaveContext& a_context)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		auto& stringTable = As<WritableStringTable>(*a_context.stringTable);

		const auto   owningStack = GetOwningStack();
		std::uint8_t flags = 0;
		if (constructed) {
			flags |= 0x01;
		}
		if (valid) {
			flags |= 0x02;
		}
		if (owningStack) {
			flags |= 0x04;
		}
		if (initialized) {
			flags |= 0x08;
		}
		if (IsPendingReset()) {
			flags |= 0x10;
		}

		const auto handleName = [&] {
			RE::BSFixedString name;
			a_context.handlePolicy->ConvertHandleToString(GetHandle(), name);
			return name;
		};

		bool ok = a_context.storage->WriteValue(flags) == ErrorCode::kSuccess &&
		          stringTable.WriteIndex(a_context.storage, currentState) &&
		          a_context.storage->WriteValue(static_cast<std::uint32_t>(remainingPropsToInit)) == ErrorCode::kSuccess;
		if (owningStack) {
			ok = ok && a_context.storage->WriteValue(owningStack->stackID) == ErrorCode::kSuccess;
		}

		if (!ok) {
			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write basic script data for %s attached to %s", type->name.c_str(), handleName().c_str());
			PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
			return false;
		}

		// An object that is not constructed has no variables yet
		if (!IsConstructed()) {
			return a_context.storage->WriteValue<std::uint32_t>(0) == ErrorCode::kSuccess;
		}

		const std::uint32_t count = type->GetTotalNumVariables();
		if (a_context.storage->WriteValue(count) != ErrorCode::kSuccess) {
			return false;  // No message in the original
		}

		for (std::uint32_t i = 0; i < count; ++i) {
			if (!As<Variable>(variables[i]).Write(a_context)) {
				RE::BSFixedString variableName("<unknown variable>");
				type->LookupMemberVariableName(variableName, i);

				char message[0x400];
				std::snprintf(message, sizeof(message), "Failed to write variable %s on script %s attached to %s to save game",
					variableName.c_str(), type->name.c_str(), handleName().c_str());
				PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
				return false;
			}
		}
		return true;
	}
}
