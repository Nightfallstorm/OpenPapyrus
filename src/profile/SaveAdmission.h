#pragma once
#include "Lifecycle.h"
#include <cstddef>

namespace OpenPapyrus::Admission
{
	static_assert(offsetof(OP_API_V3, begin_change) == 184 && offsetof(OP_API_V3, end_change) == 192);
	bool Flush(void* code, size_t size) noexcept;
	using Probe = bool (*)() noexcept;
	inline std::atomic<Probe> probe{};
	inline bool Covered() noexcept
	{
		const auto verify = probe.load();
		return verify && verify();
	}

	// A save owns the high bit exclusively. Changes reserve one count before publishing
	// their token. No lock spans a callback, a tasklet suspension or the original save.
	inline constexpr uint32_t saving = 1u << 31;
	inline std::atomic<uint32_t> state{};
	inline std::array<std::atomic<uint64_t>, 64> leases{};
	inline std::atomic<uint64_t> serial{};

	inline uint32_t Begin(const void* vm, uint64_t generation, uint64_t* out) noexcept
	{
		if (!out) {
			return OP_ACCESS_INVALID;
		}
		*out = 0;
		const auto owns = GetOpenPapyrusAPI(OP_ABI_V1)->owns_vm;
		if (!vm || !generation || !Covered() || !owns(vm) || generation != Lifecycle::Generation()) {
			return OP_ACCESS_INVALID;
		}
		auto n = state.load();
		if (n >= leases.size() || !state.compare_exchange_strong(n, n + 1)) {
			return OP_ACCESS_BUSY;
		}
		auto token = serial.load();
		if (token == UINT64_MAX || !serial.compare_exchange_strong(token, token + 1)) {
			--state;
			return OP_ACCESS_BUSY;
		}
		for (auto& slot : leases) {
			uint64_t empty = 0;
			if (slot.compare_exchange_strong(empty, token + 1)) {
				// Revalidate after reservation. A concurrent reset can invalidate the
				// caller's world even when the save manager is idle.
				if (!Covered() || !owns(vm) || generation != Lifecycle::Generation()) {
					slot.store(0);
					--state;
					return OP_ACCESS_INVALID;
				}
				*out = token + 1;
				return OP_ACCESS_OK;
			}
		}
		--state;
		return OP_ACCESS_BUSY;
	}

	inline uint32_t End(uint64_t token) noexcept
	{
		if (token) {
			for (auto& slot : leases) {
				auto expected = token;
				if (slot.compare_exchange_strong(expected, 0)) {
					--state;
					return OP_ACCESS_OK;
				}
			}
		}
		return OP_ACCESS_INVALID;
	}

	template <class Save, class Denied>
	bool Attempt(Save save, Denied denied)
	{
		uint32_t expected = 0;
		if (!state.compare_exchange_strong(expected, saving)) {
			denied();
			return false;
		}
		struct Release
		{
			~Release() { state.store(0); }
		} release;
		return save();
	}
}
