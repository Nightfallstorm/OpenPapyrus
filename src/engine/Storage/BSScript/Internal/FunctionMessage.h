#pragma once

#include "../../Storage.h"

namespace Engine::Storage::BSScript::Internal
{
	struct FunctionMessage : public RE::BSScript::Internal::FunctionMessage
	{
	public:
		// Writes the queued message: its type, the ID of its stack and, when it has one, the pending call
		bool Write(const SaveContext& a_context) const;

		// Reads a queued message written by `Write` into this message: its type, the stack it belongs to and, when it has one, the pending call. A stack or a class that is not
		// found only clears `a_ok`. False when the stream could not be read or the call could not be made
		[[nodiscard]] bool Read(const LoadContext& a_context, bool* a_ok);
	};
	static_assert(sizeof(FunctionMessage) == sizeof(RE::BSScript::Internal::FunctionMessage));
}
