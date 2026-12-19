#pragma once
#include "Lifecycle.h"

namespace OpenPapyrus::Control
{
	inline std::atomic<uint32_t> points{};
	inline bool Enabled(uint32_t point) noexcept { return (points.load(std::memory_order_acquire) & point) != 0; }
	const OP_API* Table(const OP_API* v2) noexcept;
	void Install(decltype(OP_API_V3::visit_group) visit, decltype(OP_API_V3::snapshot) snapshot, decltype(OP_API_V3::with_stack) find,
		decltype(OP_API_V3::visit_bindings) enumerate = nullptr) noexcept;

	void InstallAccess(decltype(OP_API_V3::script_view) view, decltype(OP_API_V3::visit_metadata) metadata,
		decltype(OP_API_V3::visit_arrays) arrays) noexcept;

	void InstallStacks(decltype(OP_API_V3::visit_stacks) visit, decltype(OP_API_V3::return_latent) complete) noexcept;

	class Decision
	{
	public:
		Decision() = default;
		Decision(const Decision&) = delete;
		Decision& operator=(const Decision&) = delete;
		~Decision();
		uint32_t Select(OP_Site& site, void* output = nullptr) noexcept;
		uint32_t Settle(uint32_t outcome, int32_t result = -1, const OP_Site* caller = nullptr) noexcept;
		OP_Choice choice{};
	private:
		uint64_t token{};
		OP_Controller owner{};
		int exceptions{};
	};
}
