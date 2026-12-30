#pragma once

#include "../Storage.h"

namespace Source::Storage::BSScript
{
	class ReadableStringTable : public RE::BSScript::ReadableStringTable
	{
	public:
		// Frees the strings and the pages that hold them
		void Clear();

		// Clears the table, reads the string count and then every string into the pages. False when a string could not be read
		[[nodiscard]] bool Init(RE::LoadStorageWrapper* a_storage, RE::BSScript::StringIndexSize a_indexSize);

		// Reads an index (u16 or u32 by the table's index size). `a_index` is only assigned by a successful u32 read, a u16 read always assigns it (0 when it failed)
		[[nodiscard]] bool ReadIndex(RE::LoadStorageWrapper* a_storage, std::uint32_t& a_index) const;

		// Reads a string index and resolves it. `a_out` is only assigned on success, the empty string when the index is out of range
		[[nodiscard]] bool ReadString(RE::LoadStorageWrapper* a_storage, RE::BSFixedString& a_out);

		// Reads a string index and discards it
		[[nodiscard]] bool SkipString(RE::LoadStorageWrapper* a_storage) const;
	};
	static_assert(sizeof(ReadableStringTable) == sizeof(RE::BSScript::ReadableStringTable));
}
