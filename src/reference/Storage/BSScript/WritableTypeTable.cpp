#include "WritableTypeTable.h"

#include "WritableStringTable.h"

namespace Source::Storage::BSScript
{
	namespace
	{
		// Registers a variable's name and the display name of its type
		void RegisterVariableInfoStrings(RE::BSScript::WritableStringTable& a_stringTable, const RE::BSFixedString& a_name, const RE::BSScript::TypeInfo& a_type)
		{
			auto& stringTable = As<WritableStringTable>(a_stringTable);
			stringTable.RegisterString(a_name);
			stringTable.RegisterString(RE::BSFixedString(a_type.TypeAsString().c_str()));
		}

		// The closure state the type table's per-entry writer shares, layout as the original has it
		struct TypeTableWriteContext
		{
			RE::BSStorage*                      storage;      // 00
			RE::BSScript::WritableStringTable*  stringTable;  // 08
			bool                                ok;           // 10
			std::int32_t                        variables;    // 14 - variables written for the current type
		};
		static_assert(sizeof(TypeTableWriteContext) == 0x18);

		// Writes one variable of a type: its name and the display name of its type
		bool WriteVariableInfo(TypeTableWriteContext& a_context, const RE::BSFixedString& a_name, const RE::BSScript::TypeInfo& a_type)
		{
			auto& stringTable = As<WritableStringTable>(*a_context.stringTable);

			++a_context.variables;
			a_context.ok = a_context.ok && stringTable.WriteIndex(a_context.storage, a_name);
			a_context.ok = a_context.ok && stringTable.WriteIndex(a_context.storage, RE::BSFixedString(a_type.TypeAsString().c_str()));
			return a_context.ok;
		}

		// Writes one type: its name, its parent's name ("" when it has none), its variable count and then the variables
		bool WriteTypeTableEntry(TypeTableWriteContext& a_context, const RE::BSFixedString& a_name, const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_type)
		{
			using ErrorCode = RE::BSStorageDefs::ErrorCode;

			auto& stringTable = As<WritableStringTable>(*a_context.stringTable);

			a_context.variables = 0;

			auto*                                                  type = a_type.get();
			const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> parent = type->parentTypeInfo;  // Keeps the parent alive while it is written

			a_context.ok = a_context.ok && stringTable.WriteIndex(a_context.storage, a_name);
			a_context.ok = a_context.ok && stringTable.WriteIndex(a_context.storage, parent ? parent->name : RE::BSFixedString(""));

			if (type->linkedValid != RE::BSScript::ObjectTypeInfo::LinkValidState::kLinkedValid) {
				a_context.ok = a_context.ok && a_context.storage->WriteValue<std::uint32_t>(0) == ErrorCode::kSuccess;
			} else {
				const std::uint32_t variableCount = type->GetNumVariables();
				a_context.ok = a_context.ok && a_context.storage->WriteValue(variableCount) == ErrorCode::kSuccess;
				if (a_context.ok) {
					type->ForEachVariable(RE::BSScript::ObjectTypeInfo::WalkerMode::SelfOnly, [&](const RE::BSFixedString& a_variableName, const RE::BSScript::TypeInfo& a_variableType) {
						return WriteVariableInfo(a_context, a_variableName, a_variableType);
					});
				}
				// The original overwrites `ok` here, so a write failure above is hidden when the type has no variables
				a_context.ok = a_context.variables == static_cast<std::int32_t>(variableCount);
			}
			return a_context.ok;
		}
	}

	WritableTypeTable::TypeTable* WritableTypeTable::GetOrCreate()
	{
		static_assert(sizeof(TypeTable) == 0x30);

		if (typeTable != nullptr) {
			return typeTable;
		}

		auto* heap = RE::MemoryManager::GetSingleton()->GetThreadScrapHeap();
		auto* block = static_cast<std::byte*>(heap->Allocate(sizeof(RE::ScrapHeap*) + sizeof(TypeTable), 8));
		*reinterpret_cast<RE::ScrapHeap**>(block) = heap;

		typeTable = std::construct_at(reinterpret_cast<TypeTable*>(block + sizeof(RE::ScrapHeap*)));
		return typeTable;
	}

	void WritableTypeTable::Clear()
	{
		if (auto* table = std::exchange(typeTable, nullptr)) {
			DestroyScrapHashMap(table);
		}
	}

	void WritableTypeTable::RegisterType(RE::BSScript::WritableStringTable& a_stringTable, const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_type)
	{
		auto* table = GetOrCreate();
		auto& stringTable = As<WritableStringTable>(a_stringTable);

		RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> current = a_type;
		while (current != nullptr) {
			// The original inserts (and doubles the map on a full one, then retries), CLIB's emplace grows the map itself
			if (!table->emplace(current->name, current).second) {
				break;  // Already registered, so are its ancestors
			}

			stringTable.RegisterString(current->name);

			// This type's own variables only (the ancestors are registered by the next iterations)
			current->ForEachVariable(RE::BSScript::ObjectTypeInfo::WalkerMode::SelfOnly, [&](const RE::BSFixedString& a_name, const RE::BSScript::TypeInfo& a_variableType) {
				RegisterVariableInfoStrings(a_stringTable, a_name, a_variableType);
				return true;  // Never stops the walk
			});

			current = current->parentTypeInfo;
		}
	}

	bool WritableTypeTable::Write(RE::BSScript::WritableStringTable& a_stringTable, RE::BSStorage* a_storage) const
	{
		auto* map = typeTable;
		if (!map) {
			return false;
		}

		if (a_storage->WriteValue(static_cast<std::uint32_t>(map->size())) != RE::BSStorageDefs::ErrorCode::kSuccess) {
			return false;
		}

		TypeTableWriteContext context{ a_storage, &a_stringTable, true, 0 };
		for (auto& [name, type] : *map) {
			if (!WriteTypeTableEntry(context, name, type)) {
				break;
			}
		}
		return context.ok;
	}
}
