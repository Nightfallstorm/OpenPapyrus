#pragma once

#include "../../Storage.h"

namespace Engine::Storage::BSScript::Internal
{
	class AttachedScript : public RE::BSScript::Internal::AttachedScript
	{
	public:
		// Writes the script instance of an object handle: the object's save ID, its script name, the handle and a DiskLoaded byte
		bool Write(const SaveContext& a_context, RE::SkyrimScript::SaveFileHandleReaderWriter* a_handleWriter, RE::VMHandle a_handle);

		// An entry of the object table: what `Write` wrote
		struct TableEntry
		{
			RE::VMHandle      id{ 0 };           // The object's ID in the save
			RE::BSFixedString className{ "" };   // The script
			RE::VMHandle      gameHandle{ 0 };   // What the script is attached to
			std::uint8_t      diskLoaded{ 0 };
		};

		// Reads an entry of the object table. `a_out.gameHandle` starts as the empty handle. Posts a message and returns false when the entry could not be read
		[[nodiscard]] static bool ReadTableEntry(const LoadContext& a_context, RE::SkyrimScript::SaveFileHandleReaderWriter* a_handleReader, TableEntry& a_out);
	};
	static_assert(sizeof(AttachedScript) == sizeof(RE::BSScript::Internal::AttachedScript));
}
