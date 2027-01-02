#pragma once

#include "../Storage.h"

namespace Source::Storage::BSScript
{
	// Unlike the other stubs, not derived from the CLIB class, so its functions are all static: the CLIB class ends in an array of size 0, which MSVC does not allow in a base class
	class Array
	{
	public:
		// Registers the array's strings: the element class name (class-typed arrays) and every element's strings
		static void RegisterStrings(RE::BSScript::Array& a_array, RE::BSScript::WritableStringTable& a_stringTable);

		// Writes an entry of the array table: save ID, element kind, the element class (object arrays) and the length. A null array writes zeros
		static bool WriteInfo(const SaveContext& a_context, RE::BSScript::Array* a_array);

		// Writes an array record: its save ID, then its elements. A null array gets the null record
		static bool Write(const SaveContext& a_context, RE::BSScript::Array* a_array);

		// An entry of the array table: what `WriteInfo` wrote
		struct TableEntry
		{
			RE::VMHandle      id{ 0 };
			std::uint32_t     elementKind{ 0 };  // 0 when the saved one is not a valid kind of element
			RE::BSFixedString className{ "" };   // Only for an object array
			std::uint32_t     length{ 0 };
		};

		// Reads an entry of the array table. `a_kind` is kept from entry to entry, as in the original, so a failed read leaves the previous entry's value. An invalid kind posts a message and
		// clears `a_loadOk`. Posts a message and returns false when the entry could not be read
		[[nodiscard]] static bool ReadTableEntry(const LoadContext& a_context, std::uint8_t& a_kind, TableEntry& a_out, bool* a_loadOk);

		// Reads the elements of an array record written by `Write` (its ID is read before): fills the array, which has its saved length. A null array consumes nothing. `a_arrayOk` is
		// cleared by an element that has to be cleared. False when the stream could not be read
		[[nodiscard]] static bool Read(const LoadContext& a_context, RE::BSScript::Array* a_array, bool* a_arrayOk);
	};
}
