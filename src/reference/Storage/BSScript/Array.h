#pragma once

#include "../Storage.h"

namespace Source::Storage::BSScript
{
	class Array : public RE::BSScript::Array
	{
	public:
		// Registers the array's strings: the element class name (class-typed arrays) and every element's strings
		void RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable);

		// Writes an entry of the array table: save ID, element kind, the element class (object arrays) and the length. A null array writes zeros
		static bool WriteInfo(const SaveContext& a_context, RE::BSScript::Array* a_array);

		// Writes an array record: its save ID, then its elements. A null array gets the null record
		static bool Write(const SaveContext& a_context, RE::BSScript::Array* a_array);
	};
	static_assert(sizeof(Array) == sizeof(RE::BSScript::Array));
}
