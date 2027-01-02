#pragma once

namespace Engine::Storage::BSScript
{
	class WritableStringTable : public RE::BSScript::WritableStringTable
	{
	public:
		// Empties the table, the original `PrepareSaveTables` and `CleanupSave` start from nothing
		void Clear();

		// Gives the string the next index in the table, unless it is already registered. A long string takes several indices
		void RegisterString(const RE::BSFixedString& a_string);

		// Writes the number of entries (u16 or u32 by the table's index size), then every registered string in registration order, a long one in several entries
		bool Write(RE::BSStorage* a_storage) const;

		// Writes the index a string was registered under, as a u16 or u32 by the table's index size. False when the string was never registered
		bool WriteIndex(RE::BSStorage* a_storage, const RE::BSFixedString& a_string) const;
	};
	static_assert(sizeof(WritableStringTable) == sizeof(RE::BSScript::WritableStringTable));
}
