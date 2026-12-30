#pragma once

#include "reference/Storage/Storage.h"

namespace Source::Storage::BSScript
{
	class StackFrame : public RE::BSScript::StackFrame
	{
	public:
		// Registers the strings the frame refers to: owner, function and state names, the unlinked function's metadata, self and the
		// frame's variables
		void RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable, RE::BSScript::ErrorLogger* a_logger);

		// Writes the frame: variable count, flags, function identity, the unlinked function, the instruction ordinal, self and the frame's variables
		bool Write(const SaveContext& a_context, RE::VMStackID a_stackID, std::uint32_t a_index);

		// Reads a frame written by `Write` into this frame, which `PushBlankFrame` made with the saved variable count: the functions it runs, where it stopped, self and its
		// variables. The functions are the game's, or the saved one when the game has none or a different one. `a_frameOk` is cleared by what makes the frame not
		// resumable. False when the stream could not be read
		[[nodiscard]] bool Read(const LoadContext& a_context, std::uint32_t a_index, bool* a_frameOk);
	};
	static_assert(sizeof(StackFrame) == sizeof(RE::BSScript::StackFrame));
}
