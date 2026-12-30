#pragma once

#include "../../Storage.h"

namespace Engine::Storage::BSScript::Internal
{
	class AttachedScript : public RE::BSScript::Internal::AttachedScript
	{
	public:
		// Writes the script instance of an object handle: the object's save ID, its script name, the handle and a DiskLoaded byte
		bool Write(const SaveContext& a_context, RE::SkyrimScript::SaveFileHandleReaderWriter* a_handleWriter, RE::VMHandle a_handle);
	};
	static_assert(sizeof(AttachedScript) == sizeof(RE::BSScript::Internal::AttachedScript));
}
