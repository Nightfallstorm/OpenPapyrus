#pragma once

#include "../../Storage.h"

namespace Source::Storage::BSScript::Internal
{
	struct SuspendedStack : public RE::BSScript::Internal::SuspendedStack
	{
	public:
		// Writes the suspended stack: its ID and, when it has one, the pending call
		bool Write(const SaveContext& a_context) const;

		// Reads a suspended stack written by `Write` into this record: the stack it belongs to and, when it has one, the pending call. A stack that is not found only clears
		// `a_ok`. False when the stream could not be read
		[[nodiscard]] bool Read(const LoadContext& a_context, bool* a_ok);
	};
	static_assert(sizeof(SuspendedStack) == sizeof(RE::BSScript::Internal::SuspendedStack));
}
