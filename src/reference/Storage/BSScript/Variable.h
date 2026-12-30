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

		// Reads a variable written by `Write`: the variable becomes what was saved. A class that is not loaded or an object or array that is not in the tables makes the value
		// be cleared (the type stays) and clears `a_objectOk`. False when the stream could not be read
		[[nodiscard]] bool Read(const LoadContext& a_context, bool* a_objectOk);
	};
	static_assert(sizeof(Variable) == sizeof(RE::BSScript::Variable));
}
