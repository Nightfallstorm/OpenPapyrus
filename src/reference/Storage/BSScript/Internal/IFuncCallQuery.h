#pragma once

#include "../../Storage.h"

namespace Source::Storage::BSScript::Internal
{
	class IFuncCallQuery : public RE::BSScript::Internal::IFuncCallQuery
	{
	public:
		// Registers the strings of the queued call: the class and function names, the object and the arguments (the arguments only when the call info
		// could be read)
		void RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable) const;

		// Writes the queued call: the call type, the object type's name, the function's name, the object and the arguments
		bool Write(const SaveContext& a_context) const;

		// Reads a queued call written by `Write`. A class that is not loaded only clears `a_ok`, the call is still made. `a_out` is only set when everything was read.
		// False when the stream could not be read
		[[nodiscard]] static bool Read(const LoadContext& a_context, bool* a_ok, RE::BSTSmartPointer<RE::BSScript::Internal::IFuncCallQuery>& a_out);
	};
	static_assert(sizeof(IFuncCallQuery) == sizeof(RE::BSScript::Internal::IFuncCallQuery));
}
