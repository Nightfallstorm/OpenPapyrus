#pragma once

#include "../../Storage.h"

namespace Source::Storage::BSScript::ByteCode
{
	class Argument : public RE::BSScript::ByteCode::Argument
	{
	public:
		// Writes one instruction argument: a type byte, then the value for the types that carry one
		bool Write(const SaveContext& a_context) const;
	};
	static_assert(sizeof(Argument) == sizeof(RE::BSScript::ByteCode::Argument));
}
