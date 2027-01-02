#include "ReadableStringTable.h"

namespace Engine::Storage::BSScript
{
	namespace
	{
		using StringEntry = RE::BSScript::ReadableStringTable::StringEntry;
		using EntryArray = RE::BSScrapArray<StringEntry>;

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
		delete std::exchange(entries, nullptr);  // Releases every entry's string
	}

	bool ReadableStringTable::Init(RE::LoadStorageWrapper* a_storage, RE::BSScript::StringIndexSize a_indexSize, std::vector<std::string>& a_texts)
	{
		using ErrorCode = RE::BSStorageDefs::ErrorCode;

		Clear();
		indexSize = a_indexSize;

		std::uint32_t count = 0;
		if (!ReadIndex(a_storage, count)) {
			return false;
		}

		a_texts.resize(count);
		std::string* whole = nullptr;  // The string that the last entry belongs to
		for (auto& text : a_texts) {
			std::uint16_t length = 0;
			if (a_storage->ReadValue(length) != ErrorCode::kSuccess) {
				return false;
			}

			text.resize(length);
			if (length != 0 && a_storage->Read(length, reinterpret_cast<std::byte*>(text.data())) != ErrorCode::kSuccess) {
				return false;
			}

			// A string cannot hold a NUL. One behind the first character means that the lengths are out of step with the text, vanilla writes such a save for a string of
			// 65,536 characters or more. The game tells the player that the save is corrupt when its load fails
			if (text.find('\0', 1) != std::string::npos) {
				return false;
			}

			if (whole != nullptr && text.starts_with('\0')) {
				whole->append(text, 1);  // The rest of a long string, see `WritableStringTable`
				text.clear();
			} else {
				whole = &text;
			}
		}

		// Kept in the game's layout: `SkyrimVM::LoadCallback` is still the game's code and reads from it. It does not look at `pages`
		entries = new EntryArray(count);
		for (std::uint32_t i = 0; i < count; ++i) {
			(*entries)[i].originalData = a_texts[i].c_str();
			(*entries)[i].convertedString = "";  // Converted when it is first read
		}
		return true;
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
