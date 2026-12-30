#pragma once

#include "../Storage.h"

namespace Source::Storage::BSScript
{
	class Stack : public RE::BSScript::Stack
	{
	public:
		// Registers the strings the stack holds: its return value and every frame's, from the top frame down
		void RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable, RE::BSScript::ErrorLogger* a_logger);

		// Writes an entry of the stack table: the stack ID and whether it waits on a latent function
		static bool WriteTableEntry(const SaveContext& a_context, RE::VMStackID a_stackID, bool a_waitingOnLatent);

		// Writes a stack record: its ID, then its body. A null stack gets the null record
		static bool Write(const SaveContext& a_context, RE::VMStackID a_stackID, RE::BSScript::Stack* a_stack, RE::BSScript::IStackCallbackSaveInterface* a_callbackSaveInterface);

	private:
		// Writes the body: state, freeze state, return value, flags, type, the next stack's ID, the callback, the frames (oldest first) and the tasklet
		bool WriteBody(const SaveContext& a_context, RE::BSScript::IStackCallbackSaveInterface* a_callbackSaveInterface);

		// Writes the body of a null stack: zero version bytes, a None return value, zero flags, an empty callback and no frames
		static bool WriteNullBody(const SaveContext& a_context, RE::BSScript::IStackCallbackSaveInterface* a_callbackSaveInterface);
	};
	static_assert(sizeof(Stack) == sizeof(RE::BSScript::Stack));
}
