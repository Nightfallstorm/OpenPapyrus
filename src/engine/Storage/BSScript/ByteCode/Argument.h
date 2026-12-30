#pragma once

#include "../../Storage.h"

namespace Engine::Storage::BSScript::ByteCode
{
	class Argument : public RE::BSScript::ByteCode::Argument
	{
	public:
		// Writes one instruction argument: a type byte, then the value for the types that carry one
		bool Write(const SaveContext& a_context) const;

		// Reads an argument written by `Write`: a type byte, then the value for the types that carry one. The argument is the None argument first
		[[nodiscard]] bool Read(const LoadContext& a_context);
	};
	static_assert(sizeof(Argument) == sizeof(RE::BSScript::ByteCode::Argument));
}
