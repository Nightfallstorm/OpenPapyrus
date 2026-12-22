#pragma once

namespace Engine::BSScript
{
	using namespace RE;
	using namespace RE::BSScript;

	// The table the strings of a save or a compiled script (.pex) are read into, used only while loading it. The rest of `LoadGame` and the script loader
	// are still the original code and work on the same memory, so this only adds functions to the CLIB type and must never get members of its own
	class ReadableStringTable : public RE::BSScript::ReadableStringTable
	{
	public:
		using StringPageQueue = ScrapChunkQueue<StringPage, 1>;

		// Reads the whole string table. The strings are kept as plain text here, and interned when they are first used
		bool Init(BSStorage* a_storage, StringIndexSize a_indexSize);

	private:
		void Clear();

		BSScrapArray<StringEntry>* GetOrCreateEntries();

		StringPageQueue* GetOrCreatePages();

		// Reads a number that is saved as 16 or 32 bit, depending on `indexSize`
		bool ReadIndex(BSStorage* a_storage, std::uint32_t& a_out) const;

		// Reads the text into the page, which must have space for it and its terminator
		static bool ReadString(StringPage& a_page, BSStorage* a_storage, std::uint32_t a_length, StringEntry& a_entry);
	};

	static_assert(sizeof(ReadableStringTable) == sizeof(RE::BSScript::ReadableStringTable));
}
