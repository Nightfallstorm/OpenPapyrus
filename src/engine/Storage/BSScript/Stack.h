#pragma once

#include "../Storage.h"

namespace Engine::Storage::BSScript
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

		// Reads an entry of the stack table: the stack ID and whether it waits on a latent function. Posts the message when it fails
		[[nodiscard]] static bool ReadTableEntry(const LoadContext& a_context, RE::VMStackID& a_stackID, bool& a_waitingOnLatent);

		// Reads the body of a stack record written by `Write` into this stack (made empty by the stack table): state, freeze state, return value, flags, type, the next stack, the
		// callback, the frames (oldest first) and the tasklet. `a_stackOk` is cleared by what makes the stack not resumable. False when the stream could not be read
		[[nodiscard]] bool ReadBody(const LoadContext& a_context, RE::BSScript::IStackCallbackSaveInterface* a_callbackSaveInterface, bool* a_stackOk);

	private:
		// Writes the body: state, freeze state, return value, flags, type, the next stack's ID, the callback, the frames (oldest first) and the tasklet
		bool WriteBody(const SaveContext& a_context, RE::BSScript::IStackCallbackSaveInterface* a_callbackSaveInterface);

		// Writes the body of a null stack: zero version bytes, a None return value, zero flags, an empty callback and no frames
		static bool WriteNullBody(const SaveContext& a_context, RE::BSScript::IStackCallbackSaveInterface* a_callbackSaveInterface);
	};
	static_assert(sizeof(Stack) == sizeof(RE::BSScript::Stack));
}
