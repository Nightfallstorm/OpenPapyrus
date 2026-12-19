#pragma once
#include "../../include/OpenPapyrusAPI.h"
#include <array>
#include <atomic>
#include <memory>
#include <vector>

namespace OpenPapyrus::Lifecycle
{
	inline std::atomic<uint32_t> mask{};
	inline bool Enabled(uint32_t operation = uint32_t(OP_OPERATIONS) | uint32_t(OP_SCOPES) | OP_PROFILE_ENTRY | OP_CPU_SLICE) noexcept
	{
		return (mask.load(std::memory_order_acquire) & operation) != 0;
	}

	uint64_t ListenScopes(const OP_Listener* listener) noexcept;
	const OP_API* Table(const OP_API& base) noexcept;
	uint64_t Generation() noexcept;
	void Advance() noexcept;
	using Resolver = uint32_t (*)(const void*, const void*, uint32_t, OP_Ticket*);
	void SetResolver(Resolver resolver) noexcept;
	uint32_t Identify(const void* stack, uint32_t id, OP_Ticket* out) noexcept;

	// A lease pins a slot until its paired end has returned. No registry lock crosses the ABI.
	class Dispatch
	{
	public:
		Dispatch() = default;
		Dispatch(const Dispatch&) = delete;
		Dispatch& operator=(const Dispatch&) = delete;
		~Dispatch();
		void Start(uint32_t operation, const void* vm, const void* stack = nullptr, uint32_t id = 0,
			uint32_t depth = 0, const void* self = nullptr, const void* frame = nullptr,
			const char* script = nullptr, const char* function = nullptr, uint64_t handle = 0, uint32_t flags = 0);
		void Finish(uint32_t status, int32_t result = -1, uint32_t flags = 0) noexcept;
		void Capture(const void* vm, const void* stack, uint32_t id, uint32_t depth, uint32_t flags, uint32_t status);
	private:
		struct Lease { uint32_t index; uint64_t cookie; };
		void Acquire(uint32_t operation, const void* vm, const void* stack, uint32_t id, uint32_t depth);
		OP_End event{};
		std::array<Lease, 32> leases;
		uint32_t count{};
		int exceptions{};
	};

	// The outermost call drains removals after nested running-stack guards have unwound.
	class Removals
	{
	public:
		Removals() noexcept;
		Removals(const Removals&) = delete;
		Removals& operator=(const Removals&) = delete;
		~Removals();
		void Capture(const void* vm, const void* stack, uint32_t id, uint32_t depth, uint32_t flags, uint32_t status);
	private:
		Removals* parent;
		std::vector<std::unique_ptr<Dispatch>> pending;
	};
}
