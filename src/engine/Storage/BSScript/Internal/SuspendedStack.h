#pragma once

#include "../../Storage.h"

namespace Engine::Storage::BSScript::Internal
{
	struct SuspendedStack : public RE::BSScript::Internal::SuspendedStack
	{
	public:
		// Writes the suspended stack: its ID and, when it has one, the pending call
		bool Write(const SaveContext& a_context) const;
	};
	static_assert(sizeof(SuspendedStack) == sizeof(RE::BSScript::Internal::SuspendedStack));
}
