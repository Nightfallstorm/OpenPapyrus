#include "ReadableStringTable.h"

#include "reference/Storage/ScrapChunkQueue.h"

namespace Source::Storage::BSScript
{
	namespace
	{
		using StringPageQueue = RE::BSScript::ScrapChunkQueue<RE::BSScript::StringPage, 1>;
		using StringEntry = RE::BSScript::ReadableStringTable::StringEntry;
		using EntryArray = RE::BSScrapArray<StringEntry>;

		StringPageQueue* GetOrCreatePages(RE::BSScript::ReadableStringTable& a_table)
		{
			if (a_table.pages != nullptr) {
				return a_table.pages;
			}

			// MemoryManager::Allocate(0x40, 0, false), freed with `RE::free`
			auto* queue = static_cast<StringPageQueue*>(RE::malloc(sizeof(StringPageQueue)));
			if (queue) {
				queue->heap = RE::MemoryManager::GetSingleton()->GetThreadScrapHeap();
				queue->firstChunk = nullptr;
				queue->lastChunkLink = &queue->firstChunk;
				std::memset(&queue->lastChunk, 0, 0x24);  // lastChunk .. count, pad3C is left untouched
			}
			a_table.pages = queue;
			return queue;
		}

		EntryArray* GetOrCreateEntries(RE::BSScript::ReadableStringTable& a_table)
		{
			if (a_table.entries != nullptr) {
				return a_table.entries;
			}

			// A scrap heap block: the `ScrapHeap*` that frees it, then the array
			auto* heap = RE::MemoryManager::GetSingleton()->GetThreadScrapHeap();
			auto* block = static_cast<std::byte*>(heap->Allocate(sizeof(RE::ScrapHeap*) + sizeof(EntryArray), 8));
			if (block) {
				*reinterpret_cast<RE::ScrapHeap**>(block) = heap;
				a_table.entries = std::construct_at(reinterpret_cast<EntryArray*>(block + sizeof(RE::ScrapHeap*)));
			}
			return a_table.entries;
		}

		// Reads `a_length` characters into the page, ends them with a NUL and points the entry at them. The original does not check the length against the page
		bool ReadStringIntoPage(RE::BSScript::StringPage& a_page, RE::LoadStorageWrapper* a_storage, std::uint32_t a_length, StringEntry& a_entry)
		{
			if (a_storage->Read(a_length, reinterpret_cast<std::byte*>(a_page.cursor)) != RE::BSStorageDefs::ErrorCode::kSuccess) {
				a_entry.originalData = nullptr;
				a_entry.convertedString = RE::BSFixedString("");
				return false;
			}

			a_page.cursor[a_length] = '\0';
			a_entry.originalData = a_page.cursor;
			a_entry.convertedString = RE::BSFixedString("");  // Converted when it is first read
			a_page.cursor += a_length + 1;
			return true;
		}

		// Interns an entry's text the first time it is read, and returns the interned string
		RE::BSFixedString& GetConvertedString(StringEntry& a_entry)
		{
			const char* text = a_entry.originalData;
			if (text == nullptr || *text == '\0') {
				return a_entry.convertedString;  // Nothing to convert, it stays the empty string
			}

			if (a_entry.convertedString.empty()) {
				a_entry.convertedString = RE::BSFixedString(text);
			}
			return a_entry.convertedString;
		}
	}

	void ReadableStringTable::Clear()
	{
		if (auto* stringEntries = std::exchange(entries, nullptr)) {
			auto* block = reinterpret_cast<std::byte*>(stringEntries) - sizeof(RE::ScrapHeap*);
			std::destroy_at(stringEntries);                                                       // Releases every entry's string and frees the array
			(*reinterpret_cast<RE::ScrapHeap**>(block))->Deallocate(block);  // The heap is read after the destroy, as in the original
		}

		if (auto* stringPages = std::exchange(pages, nullptr)) {
			ClearScrapChunkQueue(*stringPages);
			RE::free(stringPages);
		}
	}

	bool ReadableStringTable::Init(RE::LoadStorageWrapper* a_storage, RE::BSScript::StringIndexSize a_indexSize)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		Clear();
		indexSize = a_indexSize;

		std::uint32_t count = 0;
		bool          ok = ReadIndex(a_storage, count);
		if (count == 0) {
			return ok;
		}

		auto* stringEntries = GetOrCreateEntries(*this);
		auto* stringPages = GetOrCreatePages(*this);
		stringEntries->resize(count);

		const auto newPage = [&] {
			auto* page = AllocateQueueSlot(*stringPages);
			page->cursor = page->chars;
			page->limit = page->chars + sizeof(page->chars);
			return page;
		};

		auto* page = newPage();
		for (std::uint32_t i = 0; i < count; ++i) {
			std::uint16_t length = 0;
			if (a_storage->ReadValue(length) == ErrorCode::kSuccess) {  // A failed length read leaves `ok` alone, the original has no else branch
				auto& entry = (*stringEntries)[i];
				if (length == 0) {
					entry.originalData = "";
					entry.convertedString = RE::BSFixedString("");
				} else {
					if (page->cursor + length + 1 > page->limit) {
						page = newPage();  // The string does not fit the rest of this page
					}
					ok = ReadStringIntoPage(*page, a_storage, length, entry);
				}
			}

			if (!ok) {
				break;
			}
		}
		return ok;
	}

	bool ReadableStringTable::ReadIndex(RE::LoadStorageWrapper* a_storage, std::uint32_t& a_index) const
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		switch (indexSize.get()) {
		case RE::BSScript::StringIndexSize::kSmall:
			{
				std::uint16_t value = 0;
				const bool    ok = a_storage->ReadValue(value) == ErrorCode::kSuccess;
				a_index = value;
				return ok;
			}
		case RE::BSScript::StringIndexSize::kLarge:
			return a_storage->ReadValue(a_index) == ErrorCode::kSuccess;
		default:
			return true;  // An index size that is neither reads nothing, like the original
		}
	}

	bool ReadableStringTable::ReadString(RE::LoadStorageWrapper* a_storage, RE::BSFixedString& a_out)
	{
		std::uint32_t index = 0;
		const bool    ok = ReadIndex(a_storage, index);

		RE::BSFixedString value("");
		if (ok && entries != nullptr && index < entries->size()) {
			value = GetConvertedString((*entries)[index]);
		}

		if (ok) {
			a_out = value;
		}
		return ok;
	}

	bool ReadableStringTable::SkipString(RE::LoadStorageWrapper* a_storage) const
	{
		std::uint32_t unused = 0;
		return ReadIndex(a_storage, unused);
	}
}
