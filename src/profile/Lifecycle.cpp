#include "Lifecycle.h"

#include <chrono>
#include <exception>
#include <mutex>
#include <unordered_map>
#include <windows.h>

namespace OpenPapyrus::Lifecycle
{
	namespace
	{
		struct Slot
		{
			OP_Listener listener{};
			uint64_t token{};
			uint64_t leases{};
			bool closing{};
		};
		std::array<Slot, 32> slots;
		std::mutex gate;
		std::atomic<uint64_t> generation{ 1 };
		uint64_t lastToken{}, lastWork{}, lastLifetime{};
		std::unordered_map<const void*, OP_Ticket> tickets;
		thread_local Removals* outer{};
		std::atomic<Resolver> resolver{};

		uint32_t Lookup(const void* vm, const void* stack, uint32_t id, OP_Ticket* out) noexcept
		{
			const auto lookup = resolver.load(std::memory_order_acquire);
			if (!lookup || !vm || !stack || !out || !Enabled(OP_TERMINAL)) {
				return 0;
			}
			return lookup(vm, stack, id, out);
		}

		void Refresh() noexcept
		{
			uint32_t bits{};
			for (const auto& slot : slots) {
				if (!slot.closing) {
					bits |= slot.listener.operations;
				}
			}
			if (!bits) {
				tickets.clear();
			}
			mask.store(bits, std::memory_order_release);
		}

		uint64_t RegisterListener(const OP_Listener* listener) noexcept
		{
			if (!listener || listener->size < sizeof(OP_Listener) || !listener->operations ||
				(listener->operations & ~(uint32_t(OP_OPERATIONS) | uint32_t(OP_SCOPES) | OP_PROFILE_ENTRY | OP_CPU_SLICE)) || !listener->end ||
				((listener->operations & ~uint32_t(OP_TERMINAL)) && !listener->begin)) {
				return 0;
			}
			std::lock_guard lock(gate);
			for (auto& slot : slots) {
				if (!slot.token) {
					slot.listener = *listener;
					slot.token = ++lastToken;
					Refresh();
					return slot.token;
				}
			}
			return 0;
		}

		uint32_t Retire(uint64_t token) noexcept
		{
			std::lock_guard lock(gate);
			for (auto& slot : slots) {
				if (token && slot.token == token) {
					slot.closing = true;
					Refresh();
					if (slot.leases) {
						return OP_BUSY;
					}
					slot = {};
					return OP_DRAINED;
				}
			}
			return OP_UNKNOWN;
		}
	}

	uint64_t ListenScopes(const OP_Listener* listener) noexcept
	{
		return RegisterListener(listener);
	}

	static uint64_t Listen(const OP_Listener* listener) noexcept
	{
		if (!listener || listener->size < sizeof(OP_Listener) || (listener->operations & ~uint32_t(OP_OPERATIONS))) {
			return 0;
		}
		return RegisterListener(listener);
	}

	const OP_API* Table(const OP_API& base) noexcept
	{
		static const OP_API_V2 api{
			{ OP_ABI_V2, sizeof(OP_API_V2), base.capabilities | OP_CAP_PROCESS | OP_CAP_NATIVE_OBSERVER |
				OP_CAP_VM_LIFECYCLE | OP_CAP_TERMINAL | OP_CAP_STACK_TICKET, base.subscribe, base.read, base.unsubscribe, base.owns_vm },
			Listen, Retire, Generation, Lookup
		};
		return &api.base;
	}

	uint64_t Generation() noexcept { return generation.load(std::memory_order_acquire); }

	void Advance() noexcept
	{
		std::lock_guard lock(gate);
		tickets.clear();
		++generation;
	}

	void SetResolver(Resolver fn) noexcept { resolver.store(fn, std::memory_order_release); }

	uint32_t Identify(const void* stack, uint32_t id, OP_Ticket* out) noexcept
	{
		std::lock_guard lock(gate);
		if (!Enabled(OP_TERMINAL)) {
			return 0;
		}
		try {
			auto [it, added] = tickets.try_emplace(stack, OP_Ticket{ Generation(), 0, id, 0 });
			if (added) {
				it->second.lifetime = ++lastLifetime;
			}
			*out = it->second;
			return 1;
		} catch (...) {
			return 0;
		}
	}

	static void Forget(const void* stack) noexcept
	{
		if (Enabled()) {
			std::lock_guard lock(gate);
			tickets.erase(stack);
		}
	}

	void Dispatch::Acquire(uint32_t operation, const void* vm, const void* stack, uint32_t id, uint32_t depth)
	{
		if (!Enabled(operation)) {
			return;
		}
		std::lock_guard lock(gate);
		if (!Enabled(operation)) {
			return;
		}
		auto& b = event.boundary;
		b.vm = vm;
		b.stack_identity = reinterpret_cast<uintptr_t>(stack);
		b.operation = operation;
		b.depth = depth;
		b.thread_id = GetCurrentThreadId();
		b.work_id = ++lastWork;
		b.ticket = { Generation(), 0, id, 0 };
		// Profiling callbacks borrow frames without a lifetime ticket. Avoid allocating a ticket on the call path.
		if (stack && operation != OP_PROFILE_ENTRY && operation != OP_CPU_SLICE) {
			auto [it, added] = tickets.try_emplace(stack, b.ticket);
			if (added) {
				it->second.lifetime = ++lastLifetime;
			}
			b.ticket = it->second;
		}
		for (uint32_t i = 0; i < slots.size(); ++i) {
			auto& s = slots[i];
			if (!s.closing && (s.listener.operations & operation)) {
				++s.leases;
				leases[count++] = { i, 0 };
			}
		}
		exceptions = std::uncaught_exceptions();
	}

	void Dispatch::Start(uint32_t operation, const void* vm, const void* stack, uint32_t id,
		uint32_t depth, const void* self, const void* frame, const char* script, const char* function, uint64_t handle, uint32_t flags)
	{
		const bool profile = operation == OP_PROFILE_ENTRY;
		const auto stamp = profile ? static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count()) : 0;
		Acquire(operation, vm, stack, id, depth);
		if (!count) {
			return;
		}
		if (operation == OP_CPU_SLICE) event.boundary.flags = flags & OP_CPU_NATIVE;
		const OP_Begin begin{ event.boundary, self, frame, script, function };
		const OP_ScopeBegin scope{ begin, handle };
		const OP_ProfileEntryBegin entry{ begin, stamp };
		for (uint32_t i = 0; i < count; ++i) {
			auto& lease = leases[i];
			const auto& s = slots[lease.index].listener;
			try {
				lease.cookie = s.begin(s.context, profile ? &entry.begin : &scope.begin);
			} catch (...) {
				// Do not run an end callback with a fabricated cookie.
				std::lock_guard lock(gate);
				--slots[lease.index].leases;
				lease.index = UINT32_MAX;
			}
		}
	}

	void Dispatch::Capture(const void* vm, const void* stack, uint32_t id, uint32_t depth, uint32_t flags, uint32_t status)
	{
		Acquire(OP_TERMINAL, vm, stack, id, depth);
		event.status = status;
		event.boundary.flags = flags;
	}

	void Dispatch::Finish(uint32_t status, int32_t result, uint32_t flags) noexcept
	{
		if (!count) {
			return;
		}
		event.current_generation = Generation();
		event.status = status;
		event.result = result;
		if (event.boundary.operation != OP_CPU_SLICE) event.boundary.flags = flags;
		while (count) {
			const auto& lease = leases[--count];
			if (lease.index == UINT32_MAX) {
				continue;
			}
			const auto& s = slots[lease.index].listener;
			try {
				s.end(s.context, &event, lease.cookie);
			} catch (...) {}
			std::lock_guard lock(gate);
			--slots[lease.index].leases;
		}
	}

	Dispatch::~Dispatch()
	{
		if (count) {
			Finish(event.status ? event.status : (std::uncaught_exceptions() > exceptions ? OP_EXCEPTION : OP_OK),
				-1, event.boundary.flags);
		}
	}

	Removals::Removals() noexcept : parent(outer)
	{
		if (!parent) {
			outer = this;
		}
	}

	Removals::~Removals()
	{
		if (!parent) {
			outer = nullptr;
			for (auto& item : pending) {
				item.reset();
			}
		}
	}

	void Removals::Capture(const void* vm, const void* stack, uint32_t id, uint32_t depth, uint32_t flags, uint32_t status)
	{
		if (Enabled(OP_TERMINAL)) {
			auto& item = outer->pending.emplace_back(std::make_unique<Dispatch>());
			item->Capture(vm, stack, id, depth, flags, status);
		}
		Forget(stack);
	}
}
