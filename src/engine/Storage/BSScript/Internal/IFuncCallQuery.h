#pragma once

#include "../../Storage.h"

namespace Engine::Storage::BSScript::Internal
{
	class IFuncCallQuery : public RE::BSScript::Internal::IFuncCallQuery
	{
	public:
		// Registers the strings of the queued call: the class and function names, the object and the arguments (the arguments only when the call info
		// could be read)
		void RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable) const;

		// Writes the queued call: the call type, the object type's name, the function's name, the object and the arguments
		bool Write(const SaveContext& a_context) const;
	};
	static_assert(sizeof(IFuncCallQuery) == sizeof(RE::BSScript::Internal::IFuncCallQuery));
}
