#pragma once
#include "../profile/SaveAdmission.h"
#include <cstring>

namespace OpenPapyrus::Admission
{
	// BGSSaveLoadManager::Save_Impl with the verified prefix. Only the first
	// instruction (store R8D in its home slot) moves. Its stack effect is zero.
	struct SaveEntry
	{
		using Save = bool (*)(void*, int32_t, uint32_t, const char*);
		using Notify = void (*)();
		inline static constexpr uint8_t prefix[]{ 0x44, 0x89, 0x44, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54 };
		inline static constexpr size_t displaced = 5;
		inline static constexpr size_t bytes = 24;
		uint8_t* site{};
		uint8_t* code{};
		uint8_t entry[displaced]{};
		uint8_t bridge[bytes]{};
		Notify notify{};

		bool Intact() const noexcept
		{
			return site && code && std::memcmp(site, entry, displaced) == 0 &&
				std::memcmp(site + displaced, prefix + displaced, sizeof(prefix) - displaced) == 0 &&
				std::memcmp(code, bridge, bytes) == 0;
		}

		static bool Relative(uint8_t* out, uintptr_t target, uintptr_t next) noexcept
		{
			const auto distance = static_cast<int64_t>(target) - static_cast<int64_t>(next);
			if (distance < INT32_MIN || distance > INT32_MAX) {
				return false;
			}
			const auto value = static_cast<int32_t>(distance);
			std::memcpy(out, &value, sizeof(value));
			return true;
		}

		// Install once during the single-threaded SKSE load phase. Reserve the
		// continuation and the SKSE relay together, within rel32 range of the entry.
		template <class Reserve, class Write, class Flush>
		bool Install(uint8_t* address, Save thunk, Notify denied, Reserve reserve, Write write, Flush flush)
		{
			if (site || !address || !thunk || !denied || std::memcmp(address, prefix, sizeof(prefix)) != 0) {
				return false;
			}
			auto* block = static_cast<uint8_t*>(reserve(bytes));
			if (!block) {
				return false;
			}
			const auto next = reinterpret_cast<uintptr_t>(address + displaced);
			const auto relay = reinterpret_cast<uintptr_t>(block + 10);
			entry[0] = 0xE9;
			std::memcpy(bridge, prefix, displaced);
			bridge[5] = 0xE9;
			if (!Relative(entry + 1, relay, next) || !Relative(bridge + 6, next, relay)) {
				return false;
			}
			bridge[10] = 0xFF;
			bridge[11] = 0x25;
			static_assert(sizeof(thunk) == 8);
			std::memcpy(bridge + 16, &thunk, sizeof(thunk));
			std::memcpy(block, bridge, bytes);
			if (!flush(block, bytes) || std::memcmp(address, prefix, sizeof(prefix)) != 0) {
				return false;
			}
			notify = denied;
			code = block;
			site = address;
			return write(site, entry, displaced, prefix) && flush(site, displaced) && Intact();
		}

		bool Run(void* manager, int32_t type, uint32_t flags, const char* name) const
		{
			return Attempt([&] { return reinterpret_cast<Save>(code)(manager, type, flags, name); }, notify);
		}
	};
}
