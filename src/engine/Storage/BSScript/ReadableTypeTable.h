#pragma once

#include "../Storage.h"

namespace Engine::Storage::BSScript
{
	class ReadableTypeTable : public RE::BSScript::ReadableTypeTable
	{
	public:
		// Reads the saved type table: one entry per saved script type that still exists in the loaded game, holding where each of its saved variables is in the actual type
		// (mirror of `WritableTypeTable::Write`). False when the stream could not be read, or when there are more types than strings
		[[nodiscard]] bool Read(const LoadContext& a_context);

		// Destroys the table and frees its scrap heap block
		void Destroy();

		// Where every saved variable of a type (the ancestors' first) is in the actual object, 0xFFFFFFFF for one that is skipped. False when the type or one of its saved ancestors is
		// not in the table
		[[nodiscard]] bool GetVariableMap(const RE::BSFixedString& a_typeName, RE::BSScrapArray<std::uint32_t>& a_out) const;

	private:
		[[nodiscard]] bool AppendVariableMaps(const RE::BSFixedString& a_typeName, RE::BSScrapArray<std::uint32_t>& a_out, std::size_t a_depth) const;
	};
	static_assert(sizeof(ReadableTypeTable) == sizeof(RE::BSScript::ReadableTypeTable));
}
