#include "Object.h"

#include "ReadableStringTable.h"
#include "ReadableTypeTable.h"
#include "Variable.h"
#include "WritableStringTable.h"
#include "WritableTypeTable.h"
#include "reference/TLSTaskFlagGuard.h"
#include "reference/BSScript/Internal/VirtualMachine.h"

namespace Source::Storage::BSScript
{
	void Object::RegisterStrings(RE::BSScript::Object& a_object, RE::BSScript::WritableStringTable& a_stringTable, RE::BSScript::WritableTypeTable& a_typeTable)
	{
		As<WritableStringTable>(a_stringTable).RegisterString(a_object.currentState);

		As<WritableTypeTable>(a_typeTable).RegisterType(a_stringTable, a_object.type);

		// Only a constructed object has its member variables
		if (!a_object.IsConstructed()) {
			return;
		}

		const auto count = a_object.type->GetTotalNumVariables();
		for (std::uint32_t i = 0; i < count; ++i) {
			As<Variable>(a_object.variables[i]).RegisterStrings(a_stringTable);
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

		const std::uint64_t id = a_context.saveInterface->GetObjectSaveID(a_object);
		const bool          ok = a_context.storage->WriteValue(id) == ErrorCode::kSuccess && WriteBody(a_context, *a_object);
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

	bool Object::WriteBody(const SaveContext& a_context, RE::BSScript::Object& a_object)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		auto& stringTable = As<WritableStringTable>(*a_context.stringTable);

		const auto   owningStack = a_object.GetOwningStack();
		std::uint8_t flags = 0;
		if (a_object.constructed) {
			flags |= 0x01;
		}
		if (a_object.valid) {
			flags |= 0x02;
		}
		if (owningStack) {
			flags |= 0x04;
		}
		if (a_object.initialized) {
			flags |= 0x08;
		}
		if (a_object.IsPendingReset()) {
			flags |= 0x10;
		}

		const auto handleName = [&] {
			RE::BSFixedString name;
			a_context.handlePolicy->ConvertHandleToString(a_object.GetHandle(), name);
			return name;
		};

		bool ok = a_context.storage->WriteValue(flags) == ErrorCode::kSuccess &&
		          stringTable.WriteIndex(a_context.storage, a_object.currentState) &&
		          a_context.storage->WriteValue(static_cast<std::uint32_t>(a_object.remainingPropsToInit)) == ErrorCode::kSuccess;
		if (owningStack) {
			ok = ok && a_context.storage->WriteValue(owningStack->stackID) == ErrorCode::kSuccess;
		}

		if (!ok) {
			const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk14);

			char message[0x400];
			std::snprintf(message, sizeof(message), "Failed to write basic script data for %s attached to %s", a_object.type->name.c_str(), handleName().c_str());
			PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
			return false;
		}

		// An object that is not constructed has no variables yet
		if (!a_object.IsConstructed()) {
			return a_context.storage->WriteValue<std::uint32_t>(0) == ErrorCode::kSuccess;
		}

		const std::uint32_t count = a_object.type->GetTotalNumVariables();
		if (a_context.storage->WriteValue(count) != ErrorCode::kSuccess) {
			return false;  // No message in the original
		}

		for (std::uint32_t i = 0; i < count; ++i) {
			if (!As<Variable>(a_object.variables[i]).Write(a_context)) {
				RE::BSFixedString variableName("<unknown variable>");
				a_object.type->LookupMemberVariableName(variableName, i);

				char message[0x400];
				std::snprintf(message, sizeof(message), "Failed to write variable %s on script %s attached to %s to save game",
					variableName.c_str(), a_object.type->name.c_str(), handleName().c_str());
				PostSaveMessage(a_context, message, RE::BSScript::ErrorLogger::Severity::kError);
				return false;
			}
		}
		return true;
	}

	bool Object::ReadDetachedEntry(const LoadContext& a_context, RE::VMHandle& a_id, RE::BSFixedString& a_className)
	{
		const bool ok = a_context.vm->ReadVMHandle(a_context.storage, a_id) && As<ReadableStringTable>(*a_context.stringTable).ReadString(a_context.storage, a_className);
		if (!ok) {
			PostLoadMessage(a_context, "Unable to load object table entry from save game", RE::BSScript::ErrorLogger::Severity::kError);
		}
		return ok;
	}

	bool Object::ReadQueuedUnbind(const LoadContext& a_context, RE::VMHandle& a_id, std::uint32_t& a_refCount)
	{
		return a_context.vm->ReadVMHandle(a_context.storage, a_id) && a_context.storage->ReadValue(a_refCount) == RE::BSStorageDefs::ErrorCode::kSuccess;
	}

	bool Object::Read(const LoadContext& a_context, RE::BSScript::Object* a_object, bool* a_objectOk, RE::VMStackID* a_ownerStackID)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;
		using Severity = RE::BSScript::ErrorLogger::Severity;
		constexpr std::uint32_t kSkipped = 0xFFFFFFFF;

		const Source::TLSTaskFlagGuard taskGuard(Source::TLSTaskFlagGuard::unk16);

		auto& strings = As<ReadableStringTable>(*a_context.stringTable);

		const auto handleText = [&] {
			RE::BSFixedString text("");
			a_context.handlePolicy->ConvertHandleToString(a_object->GetHandle(), text);
			return text;
		};

		// Flags: 0x01 constructed, 0x02 valid, 0x04 has an owning stack, 0x08 initialized, 0x10 pending reset
		std::uint8_t flags = 0;
		const bool   flagsRead = a_context.storage->ReadValue(flags) == ErrorCode::kSuccess;
		if (a_object) {
			a_object->constructed = (flags & 0x01) != 0;
			a_object->valid = (flags & 0x02) != 0;
			a_object->initialized = (flags & 0x08) != 0;
		}

		RE::BSFixedString state("");
		std::uint32_t     remainingProps = 0;
		bool              headerOk = flagsRead && strings.ReadString(a_context.storage, state) && a_context.storage->ReadValue(remainingProps) == ErrorCode::kSuccess;
		if (a_object) {
			a_object->currentState = state;
			a_object->remainingPropsToInit = remainingProps;
		}

		*a_ownerStackID = 0;
		bool ownerOk = true;
		if (flags & 0x04) {
			headerOk = headerOk && a_context.storage->ReadValue(*a_ownerStackID) == ErrorCode::kSuccess;
			if (a_object) {
				RE::BSTSmartPointer<RE::BSScript::Stack> owner;
				ownerOk = a_context.vm->GetStackByID(*a_ownerStackID, owner);
				if (owner) {
					a_object->owningStack = reinterpret_cast<std::uintptr_t>(owner.get());  // A plain store: the pending reset bit starts clear
					owner->IncRef();
				}
			}
		}

		if ((flags & 0x10) && a_object) {
			a_object->LockPendingReset();
		}

		if (a_object && (!headerOk || !ownerOk)) {
			PostLoadMessageF(a_context, Severity::kError, "Failed to read basic script data for %s attached to %s", a_object->type->name.c_str(), handleText().c_str());
		}

		*a_objectOk = *a_objectOk && ownerOk;

		const std::uint32_t actualVariableCount = a_object ? a_object->type->GetTotalNumVariables() : 0;

		std::uint32_t savedVariableCount = 0;
		if (!headerOk || a_context.storage->ReadValue(savedVariableCount) != ErrorCode::kSuccess) {
			if (a_object) {
				PostLoadMessageF(a_context, Severity::kError, "Failed to read variable count for script %s attached to %s from save", a_object->type->name.c_str(), handleText().c_str());
			}
			return false;
		}

		// Saved variable i -> the variable of the actual object, from the type table the load built
		RE::BSScrapArray<std::uint32_t> variableMap;
		bool                            hasVariableMap = false;
		if (a_object) {
			hasVariableMap = As<ReadableTypeTable>(*a_context.typeTable).GetVariableMap(a_object->type->name, variableMap);
			if (!hasVariableMap) {
				PostLoadMessageF(a_context, Severity::kWarning, "Could not find type %s in the type table in save", a_object->type->name.c_str());
			}
		}

		bool ok = true;
		for (std::uint32_t i = 0; i < savedVariableCount; ++i) {
			RE::BSScript::Variable variable;
			ok = As<Variable>(variable).Read(a_context, a_objectOk);

			if (a_object && hasVariableMap) {
				if (!ok) {
					PostLoadMessageF(a_context, Severity::kError, "Failed to read variable data for variable %u on script %s attached to  from save", i, a_object->type->name.c_str());  // The original's format has no handle argument
				} else if (i < variableMap.size() && variableMap[i] != kSkipped) {
					if (variableMap[i] >= actualVariableCount) {
						PostLoadMessageF(a_context, Severity::kWarning, "Variable index %u from variable index table on script %s loaded from save is out of range. Variable NOT loaded.", variableMap[i], a_object->type->name.c_str());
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
}
