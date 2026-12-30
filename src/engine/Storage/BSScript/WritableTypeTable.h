#pragma once

#include "../Storage.h"

namespace Engine::Storage::BSScript
{
	class WritableTypeTable : public RE::BSScript::WritableTypeTable
	{
	public:
		using TypeTable = RE::BSTScrapHashMap<RE::BSFixedString, RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>>;

		// The type table, created on first use
		TypeTable* GetOrCreate();

		// Destroys the table, a scrap heap block that is freed through the heap stored in front of it
		void Clear();

		// Registers an ObjectTypeInfo and its ancestors (until one is already registered), adding every new type's name and the
		// names of its variables and their types to the writable string table
		void RegisterType(RE::BSScript::WritableStringTable& a_stringTable, const RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo>& a_type);

		// Writes the number of types, then every type: its name, its parent's name, and its own variables (name and type name)
		bool Write(RE::BSScript::WritableStringTable& a_stringTable, RE::BSStorage* a_storage) const;
	};
	static_assert(sizeof(WritableTypeTable) == sizeof(RE::BSScript::WritableTypeTable));
}
