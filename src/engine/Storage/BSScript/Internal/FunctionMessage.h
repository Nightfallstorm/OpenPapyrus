#pragma once

#include "../../Storage.h"

namespace Engine::Storage::BSScript::Internal
{
	struct FunctionMessage : public RE::BSScript::Internal::FunctionMessage
	{
	public:
		// Writes the queued message: its type, the ID of its stack and, when it has one, the pending call
		bool Write(const SaveContext& a_context) const;
	};
	static_assert(sizeof(FunctionMessage) == sizeof(RE::BSScript::Internal::FunctionMessage));
}
