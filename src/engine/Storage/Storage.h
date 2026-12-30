#pragma once

namespace Engine::Storage
{
	// What the writers of the VM's data need besides the data itself. Everything points into the VM
	struct SaveContext
	{
		RE::SaveStorageWrapper*                 storage;
		RE::BSScript::WritableStringTable*      stringTable;
		RE::BSScript::IVMSaveLoadInterface*     saveInterface;  // Save IDs
		RE::BSScript::ErrorLogger*              errorLogger;
		RE::BSScript::IObjectHandlePolicy*      handlePolicy;
	};

	// Views a CLIB object as the stub with its save functions. The stub only adds functions, so it is the same object
	template <class Stub, class Base>
	[[nodiscard]] std::conditional_t<std::is_const_v<Base>, const Stub, Stub>& As(Base& a_base)
	{
		static_assert(std::is_base_of_v<std::remove_const_t<Base>, Stub>, "The stub must derive from the CLIB class");
		static_assert(sizeof(Stub) == sizeof(Base), "The stub must not add data");
		return static_cast<std::conditional_t<std::is_const_v<Base>, const Stub, Stub>&>(a_base);
	}

	// A scrap heap block holds the `ScrapHeap*` (8 bytes) and then the map. Destroys the map, then frees the block through the stored heap
	template <class Map>
	void DestroyScrapHashMap(Map* a_map)
	{
		auto* block = reinterpret_cast<std::byte*>(a_map) - sizeof(RE::ScrapHeap*);
		std::destroy_at(a_map);
		(*reinterpret_cast<RE::ScrapHeap**>(block))->Deallocate(block);  // The heap is read after the destroy, as in the original
	}

	// The VM's `FormatAndPostMessage`: formats the text with its severity and posts it to the error logger
	void PostSaveMessage(const SaveContext& a_context, const char* a_message, RE::BSScript::ErrorLogger::Severity a_severity);
}
