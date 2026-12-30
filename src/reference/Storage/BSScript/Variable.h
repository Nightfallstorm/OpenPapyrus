#pragma once

#include "../Storage.h"

namespace Source::Storage::BSScript
{
	class Variable : public RE::BSScript::Variable
	{
	public:
		// Registers the strings of the variable: the class name of an object or object array, the text of a string. Nothing for the other types
		void RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable) const;

		// Writes the variable: a kind byte, then the value by kind (an int, a float's bits or a bool as 4 bytes, a string's index, an object's or array's save ID)
		bool Write(const SaveContext& a_context) const;
	};
	static_assert(sizeof(Variable) == sizeof(RE::BSScript::Variable));
}
