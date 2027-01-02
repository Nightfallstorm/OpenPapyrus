#pragma once

#include "../Storage.h"

namespace Source::Storage::BSScript
{
	// Unlike the other stubs, not derived from the CLIB class, so its functions are all static: the CLIB class ends in an array of size 0, which MSVC does not allow in a base class
	class Object
	{
	public:
		// Registers the strings the object holds directly (its current state, its member strings), and its type with the types it
		// inherits from
		static void RegisterStrings(RE::BSScript::Object& a_object, RE::BSScript::WritableStringTable& a_stringTable, RE::BSScript::WritableTypeTable& a_typeTable);

		// Writes an object record: its save ID, then its body. A null object gets the null record. `a_handle` is the handle it is attached to, for messages
		static bool Write(const SaveContext& a_context, RE::VMHandle a_handle, RE::BSScript::Object* a_object);

		// Writes a detached object (awaiting cleanup): its save ID and script name. One iteration of the original's loop
		static bool WriteDetached(const SaveContext& a_context, RE::BSScript::Object* a_object);

		// Writes a queued unbind: the object's save ID and the number of references to release. One iteration of the original's loop
		static bool WriteQueuedUnbind(const SaveContext& a_context, RE::BSScript::Object* a_object, std::uint32_t a_refCount);

		// Reads an entry of the detached objects: the object's ID in the save and its script. Posts a message and returns false when it could not be read
		[[nodiscard]] static bool ReadDetachedEntry(const LoadContext& a_context, RE::VMHandle& a_id, RE::BSFixedString& a_className);

		// Reads a queued unbind: the object's ID in the save and the number of references to release
		[[nodiscard]] static bool ReadQueuedUnbind(const LoadContext& a_context, RE::VMHandle& a_id, std::uint32_t& a_refCount);

		// Reads the body of an object record written by `Write` (its ID is read before) into the object: flags, state, the properties left to initialize, the owning stack, then the
		// member variables, each to the slot the type table maps it to. A null object reads the record and keeps nothing. `a_objectOk` is cleared by what leaves the object
		// incomplete, `a_ownerStackID` is the ID of the stack that owns it (0 when none). False when the stream could not be read
		[[nodiscard]] static bool Read(const LoadContext& a_context, RE::BSScript::Object* a_object, bool* a_objectOk, RE::VMStackID* a_ownerStackID);

	private:
		// Writes the body: flags, state name, remaining property count, the owning stack's ID (when it has one), then the member variables
		static bool WriteBody(const SaveContext& a_context, RE::BSScript::Object& a_object);

		// Writes the body of a null object: a zero flag byte, the empty state name and three zero u32 fields
		static bool WriteNullBody(const SaveContext& a_context);
	};
}
