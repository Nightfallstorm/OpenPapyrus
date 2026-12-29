#include "ReadableStringTable.h"

#include "RE/M/MemoryManager.h"
#include "RE/S/ScrapHeap.h"

namespace
{
	using namespace RE;
	using StringPage = BSScript::StringPage;
	using StringPageQueue = Engine::BSScript::ReadableStringTable::StringPageQueue;
	using StringPageChunk = StringPageQueue::Chunk;

	static_assert(sizeof(StringPageChunk) == 0x1018);

	constexpr std::size_t kPageSize = sizeof(StringPage::chars);

	std::uint16_t SwapBytes(std::uint16_t a_value) { return _byteswap_ushort(a_value); }
	std::uint32_t SwapBytes(std::uint32_t a_value) { return _byteswap_ulong(a_value); }

	bool Read(BSStorage* a_storage, std::size_t a_size, void* a_out)
	{
		constexpr BSStorageDefs::ErrorCode kSuccess{ 0 };
		return a_storage->Read(a_size, static_cast<std::byte*>(a_out)) == kSuccess;
	}

	template <class T>
	bool ReadValue(BSStorage* a_storage, T& a_out)
	{
		T value{};
		if (!Read(a_storage, sizeof(T), &value)) {
			return false;
		}

		a_out = a_storage->swapBytes ? SwapBytes(value) : value;
		return true;
	}

	// Links the chunk in as the last one. A chunk holds a single page, so the queue is always full after this and every page gets its own chunk
	StringPage* PushChunk(StringPageQueue& a_pages, StringPageChunk* a_chunk)
	{
		StringPage* page = a_chunk->items;

		a_chunk->next = nullptr;
		*a_pages.lastChunkLink = a_chunk;
		a_pages.lastChunkLink = &a_chunk->next;
		a_pages.lastChunk = a_chunk;
		if (a_pages.readPos == nullptr) {
			a_pages.readPos = page;
		}

		++a_pages.count;
		a_pages.writePos = page + 1;
		return page;
	}

	StringPage* AddPage(StringPageQueue& a_pages)
	{
		StringPageChunk* chunk = a_pages.freeList;
		if (chunk != nullptr) {
			a_pages.freeList = chunk->next;
		} else {
			chunk = static_cast<StringPageChunk*>(a_pages.heap->Allocate(sizeof(StringPageChunk), alignof(StringPageChunk)));
		}

		StringPage* page = PushChunk(a_pages, chunk);
		page->cursor = page->chars;
		page->limit = page->chars + kPageSize;
		return page;
	}

	// A page for one string that is longer than `StringPage::chars`. The text follows the chunk in the same allocation, so the original code that destroys
	// the table after loading frees it as well. The page is full after that string, and the next one gets a normal page again
	StringPage* AddLongStringPage(StringPageQueue& a_pages, std::size_t a_size)
	{
		auto* chunk = static_cast<StringPageChunk*>(a_pages.heap->Allocate(sizeof(StringPageChunk) + a_size, alignof(StringPageChunk)));

		StringPage* page = PushChunk(a_pages, chunk);
		page->cursor = reinterpret_cast<char*>(chunk + 1);
		page->limit = page->cursor + a_size;
		return page;
	}
}

namespace Engine::BSScript
{
	bool ReadableStringTable::Init(BSStorage* a_storage, StringIndexSize a_indexSize)
	{
		Clear();
		indexSize = a_indexSize;

		std::uint32_t stringCount = 0;
		bool          success = ReadIndex(a_storage, stringCount);
		if (stringCount == 0) {
			return success;
		}

		auto* stringEntries = GetOrCreateEntries();
		auto* stringPages = GetOrCreatePages();

		stringEntries->reserve(stringCount);
		stringEntries->resize(stringCount);

		const BSFixedString emptyString("");

		StringPage* page = AddPage(*stringPages);
		for (std::uint32_t i = 0; i < stringCount; ++i) {
			std::uint16_t length = 0;
			if (!ReadValue(a_storage, length)) {
				// The original does not treat this as an error by itself, and goes on with the result of the previous string
				if (!success) {
					break;
				}
				continue;
			}

			StringEntry& entry = (*stringEntries)[i];
			entry.convertedString = emptyString;
			if (length == 0) {
				entry.originalData = "";
			} else {
				const std::size_t size = static_cast<std::size_t>(length) + 1;
				if (page->cursor + size > page->limit) {
					// DIVERGENCE: Give a string that does not fit into an empty page either a page of its own size
					// Vanilla reads it into a normal page anyway, which overwrites the `cursor` behind the text and crashes
					page = size > kPageSize ? AddLongStringPage(*stringPages, size) : AddPage(*stringPages);
				}
				success = ReadString(*page, a_storage, length, entry);
			}

			if (!success) {
				break;
			}
		}

		return success;
	}

	void ReadableStringTable::Clear()
	{
		if (auto* stringEntries = std::exchange(entries, nullptr)) {
			// The scrap heap that owns the array is saved in front of it
			auto* block = reinterpret_cast<std::byte*>(stringEntries) - sizeof(ScrapHeap*);
			std::destroy_at(stringEntries);
			(*reinterpret_cast<ScrapHeap**>(block))->Deallocate(block);
		}

		if (auto* stringPages = std::exchange(pages, nullptr)) {
			const auto freeChunks = [&](StringPageChunk* a_chunk) {
				while (a_chunk != nullptr) {
					stringPages->heap->Deallocate(std::exchange(a_chunk, a_chunk->next));
				}
			};
			freeChunks(stringPages->firstChunk);
			freeChunks(stringPages->freeList);
			RE::free(stringPages);
		}
	}

	BSScrapArray<ReadableStringTable::StringEntry>* ReadableStringTable::GetOrCreateEntries()
	{
		using EntryArray = BSScrapArray<StringEntry>;

		if (entries == nullptr) {
			auto* heap = MemoryManager::GetSingleton()->GetThreadScrapHeap();
			auto* block = static_cast<std::byte*>(heap->Allocate(sizeof(ScrapHeap*) + sizeof(EntryArray), 8));
			*reinterpret_cast<ScrapHeap**>(block) = heap;
			entries = std::construct_at(reinterpret_cast<EntryArray*>(block + sizeof(ScrapHeap*)));
		}
		return entries;
	}

	ReadableStringTable::StringPageQueue* ReadableStringTable::GetOrCreatePages()
	{
		if (pages == nullptr) {
			pages = static_cast<StringPageQueue*>(RE::malloc(sizeof(StringPageQueue)));
			pages->heap = MemoryManager::GetSingleton()->GetThreadScrapHeap();
			pages->firstChunk = nullptr;
			pages->lastChunkLink = &pages->firstChunk;
			pages->lastChunk = nullptr;
			pages->freeList = nullptr;
			pages->writePos = nullptr;
			pages->readPos = nullptr;
			pages->count = 0;
		}
		return pages;
	}

	bool ReadableStringTable::ReadIndex(BSStorage* a_storage, std::uint32_t& a_out) const
	{
		switch (indexSize.get()) {
		case StringIndexSize::kSmall:
			{
				std::uint16_t value = 0;
				const bool    success = ReadValue(a_storage, value);
				a_out = value;
				return success;
			}
		case StringIndexSize::kLarge:
			return ReadValue(a_storage, a_out);
		default:
			return true;
		}
	}

	bool ReadableStringTable::ReadString(StringPage& a_page, BSStorage* a_storage, std::uint32_t a_length, StringEntry& a_entry)
	{
		if (!Read(a_storage, a_length, a_page.cursor)) {
			a_entry.originalData = nullptr;
			return false;
		}

		a_page.cursor[a_length] = '\0';
		a_entry.originalData = a_page.cursor;
		a_page.cursor += a_length + 1;
		return true;
	}
}
