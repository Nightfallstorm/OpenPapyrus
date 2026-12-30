#pragma once

#include "../Storage.h"

namespace Engine::Storage::BSScript
{
	class Object : public RE::BSScript::Object
	{
	public:
		// Registers the strings the object holds directly (its current state, its member strings), and its type with the types it
		// inherits from
		void RegisterStrings(RE::BSScript::WritableStringTable& a_stringTable, RE::BSScript::WritableTypeTable& a_typeTable);

		// Writes an object record: its save ID, then its body. A null object gets the null record. `a_handle` is the handle it is attached to, for messages
		static bool Write(const SaveContext& a_context, RE::VMHandle a_handle, RE::BSScript::Object* a_object);

		// Writes a detached object (awaiting cleanup): its save ID and script name. One iteration of the original's loop
		static bool WriteDetached(const SaveContext& a_context, RE::BSScript::Object* a_object);

		// Writes a queued unbind: the object's save ID and the number of references to release. One iteration of the original's loop
		static bool WriteQueuedUnbind(const SaveContext& a_context, RE::BSScript::Object* a_object, std::uint32_t a_refCount);

	private:
		// Writes the body: flags, state name, remaining property count, the owning stack's ID (when it has one), then the member variables
		bool WriteBody(const SaveContext& a_context);

		// Writes the body of a null object: a zero flag byte, the empty state name and three zero u32 fields
		static bool WriteNullBody(const SaveContext& a_context);
	};
	static_assert(sizeof(Object) == sizeof(RE::BSScript::Object));
}
