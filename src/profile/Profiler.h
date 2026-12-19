#pragma once
#include "../../include/OpenPapyrusAPI.h"
#include <atomic>

namespace OpenPapyrus::Profile
{
	// Producers never execute consumer code or retain VM-owned objects.
	inline std::atomic<uint32_t> interests{ 0 };
	inline bool Enabled(uint32_t kinds = OP_ALL) noexcept
	{
		return (interests.load(std::memory_order_acquire) & kinds) != 0;
	}

	void SetVM(const void* vm) noexcept;
	void Reset() noexcept;
	void Record(uint32_t kind, uint32_t stack, uint32_t depth, uint32_t reason = OP_NORMAL,
		const char* script = "", const char* state = "", const char* function = "", bool native = false) noexcept;
}
