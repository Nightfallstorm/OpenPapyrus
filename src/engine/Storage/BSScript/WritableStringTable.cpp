#include "WritableStringTable.h"

#include "engine/Storage/ScrapChunkQueue.h"
#include "engine/Storage/Storage.h"

namespace Engine::Storage::BSScript
{
	namespace
	{
		using StringArray = RE::BSScript::ScrapChunkQueue<RE::BSFixedString, 32>;
		using ReferenceMap = RE::BSTScrapHashMap<RE::BSFixedString, std::uint32_t>;

		// Vanilla reads every entry into a page of 4,096 characters, with a NUL behind it, and writes past the end of the page when that does not fit. So a longer string
		// takes several entries, and all but the first start with a NUL, which a string cannot hold. No index refers to those: vanilla skips them and only sees the
		// first part, `ReadableStringTable` joins them again
		constexpr std::size_t kMaxEntryLength = sizeof(RE::BSScript::StringPage::chars) - 1;

		StringArray* GetOrCreateStringArray(RE::BSScript::WritableStringTable& a_table)
		{
			if (a_table.stringArray != nullptr) {
				return a_table.stringArray;
			}

			// MemoryManager::Allocate(0x40, 0, false), freed with `RE::free`
			auto* array = static_cast<StringArray*>(RE::malloc(sizeof(StringArray)));
			if (array) {
				array->heap = RE::MemoryManager::GetSingleton()->GetThreadScrapHeap();
				array->firstChunk = nullptr;
				array->lastChunkLink = &array->firstChunk;
				std::memset(&array->lastChunk, 0, 0x24);  // lastChunk .. count, pad3C is left untouched
			}

			auto* previous = std::exchange(a_table.stringArray, array);
			if (previous == nullptr) {
				return array;
			}

			ClearScrapChunkQueue(*previous);
			RE::free(previous);
			return a_table.stringArray;
		}

		ReferenceMap* GetOrCreateReferenceMap(RE::BSScript::WritableStringTable& a_table)
		{
			static_assert(sizeof(ReferenceMap) == 0x30);

			if (a_table.referenceMap != nullptr) {
				return a_table.referenceMap;
			}

			auto*         heap = RE::MemoryManager::GetSingleton()->GetThreadScrapHeap();
			auto*         block = static_cast<std::byte*>(heap->Allocate(sizeof(RE::ScrapHeap*) + sizeof(ReferenceMap), 8));
			ReferenceMap* map = nullptr;
			if (block) {
				*reinterpret_cast<RE::ScrapHeap**>(block) = heap;
				map = std::construct_at(reinterpret_cast<ReferenceMap*>(block + sizeof(RE::ScrapHeap*)));  // the map constructor
			}

			if (auto* previous = std::exchange(a_table.referenceMap, map)) {
				DestroyScrapHashMap(previous);
			}
			return a_table.referenceMap;
		}
	}

	void WritableStringTable::Clear()
	{
		if (auto* array = std::exchange(stringArray, nullptr)) {
			ClearScrapChunkQueue(*array);
			RE::free(array);
		}
		if (auto* map = std::exchange(referenceMap, nullptr)) {
			DestroyScrapHashMap(map);
		}
	}

	void WritableStringTable::RegisterString(const RE::BSFixedString& a_string)
	{
		auto* map = GetOrCreateReferenceMap(*this);
		if (map->find(a_string) != map->end()) {
			return;  // The original walks the chain from the home slot, comparing the (interned) string pointers
		}

		auto*               array = GetOrCreateStringArray(*this);
		const std::uint32_t index = array->count;  // The index the new string will occupy

		const auto addEntry = [&] {
			if (auto* slot = AllocateQueueSlot(*array)) {
				std::construct_at(slot, a_string);  // A copy into raw memory
			}
		};
		addEntry();
		// The entries behind the first one hold one character less, because they start with a NUL
		const std::size_t length = std::strlen(a_string.c_str());  // What `Write` sees, `length()` only has 24 bits
		for (std::size_t saved = kMaxEntryLength; saved < length; saved += kMaxEntryLength - 1) {
			addEntry();
		}

		map->emplace(a_string, index);  // The original inserts and, on failure, doubles the map and retries. CLIB grows it itself
	}

	bool WritableStringTable::Write(RE::BSStorage* a_storage) const
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		const auto* array = stringArray;
		const auto  count = array->count;

		bool ok = true;
		if (indexSize == RE::BSScript::StringIndexSize::kSmall) {
			ok = a_storage->WriteValue(static_cast<std::uint16_t>(count)) == ErrorCode::kSuccess;
		} else if (indexSize == RE::BSScript::StringIndexSize::kLarge) {
			ok = a_storage->WriteValue(count) == ErrorCode::kSuccess;
		}

		// The strings in the order they were registered: from the read position through the chunks, `count` of them. A long string is there once for every entry it takes
		const auto*              chunk = array->firstChunk;
		const RE::BSFixedString* cursor = array->readPos;
		std::string_view         rest;  // What the last entry left of its string
		for (std::uint32_t i = 0; ok && i < count; ++i) {
			std::string entry;
			if (rest.empty()) {
				rest = cursor->c_str();
			} else {
				entry = '\0';
			}

			const auto part = rest.substr(0, kMaxEntryLength - entry.size());
			rest.remove_prefix(part.size());
			entry += part;
			ok = a_storage->WriteValue(static_cast<std::uint16_t>(entry.size())) == ErrorCode::kSuccess &&
			     a_storage->WriteBuffered(reinterpret_cast<const std::byte*>(entry.data()), entry.size()) == ErrorCode::kSuccess;

			++cursor;
			if (cursor >= chunk->items + std::size(chunk->items)) {
				chunk = chunk->next;
				if (chunk) {
					cursor = chunk->items;
				}
			}
		}
		return ok;
	}

	bool WritableStringTable::WriteIndex(RE::BSStorage* a_storage, const RE::BSFixedString& a_string) const
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		const auto* map = referenceMap;
		if (!map) {
			return false;
		}

		// Keyed by the string's pointer, so only a string registered as this very pooled string is found (the original hashes the pointer with 0x140C06570)
		const auto found = map->find(a_string);
		if (found == map->end()) {
			return false;
		}

		const std::uint32_t index = found->second;
		switch (indexSize.get()) {
		case RE::BSScript::StringIndexSize::kSmall:
			return a_storage->WriteValue(static_cast<std::uint16_t>(index)) == ErrorCode::kSuccess;
		case RE::BSScript::StringIndexSize::kLarge:
			return a_storage->WriteValue(index) == ErrorCode::kSuccess;
		default:
			return true;  // An index size that is neither writes nothing, like the original
		}
	}
}
