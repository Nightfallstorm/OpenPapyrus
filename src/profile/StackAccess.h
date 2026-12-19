#pragma once
#include "../../include/OpenPapyrusAPI.h"
#include <atomic>
#include <unordered_map>

namespace OpenPapyrus::Control
{
	// Multiple execution paths may run concurrently. Only the short read visit is exclusive.
	// No reader waits for the end of an update or for a worker serving a native call.
	inline std::atomic<uint32_t> activePaths{};
	inline thread_local uint32_t pathDepth{};
	inline thread_local bool atCheckpoint{};
	inline constexpr uint32_t inspecting = 0x80000000u;

	struct Execution
	{
		Execution() noexcept
		{
			if (pathDepth++ == 0) {
				auto n = activePaths.load();
				for (;;) {
					if (n == inspecting) {
						activePaths.wait(inspecting);
						n = activePaths.load();
					} else if (activePaths.compare_exchange_weak(n, n + 1)) {
						break;
					}
				}
			}
		}
		Execution(const Execution&) = delete;
		~Execution()
		{
			if (--pathDepth == 0) {
				--activePaths;
			}
		}
	};

	struct Inspection
	{
		Inspection() noexcept
		{
			if (pathDepth && (!atCheckpoint || pathDepth != 1)) {
				return;
			}
			auto expected = pathDepth;
			held = activePaths.compare_exchange_strong(expected, inspecting);
		}
		Inspection(const Inspection&) = delete;
		void Release() noexcept
		{
			if (held) {
				activePaths.store(pathDepth);
				activePaths.notify_all();
				held = false;
			}
		}
		~Inspection() { Release(); }
		bool held{};
	};

	inline bool SameTicket(const OP_Ticket& a, const OP_Ticket& b) noexcept
	{
		return a.lifetime && a.lifetime == b.lifetime && a.generation == b.generation && a.stack_id == b.stack_id;
	}

	// Serialized by runningStacksLock. Mint lazily so unobserved waits need no allocation.
	class WaitRegistry
	{
	public:
		void Forget(uint32_t id) { waits.erase(id); }
		void Clear() { waits.clear(); }
		bool Match(const OP_Wait& w, const OP_Ticket& live, const void* frame, const void* fn) const
		{
			const auto it = waits.find(live.stack_id);
			return it != waits.end() && w.serial && it->second.serial == w.serial &&
				SameTicket(w.ticket, live) && SameTicket(it->second.ticket, live) &&
				it->second.frame_identity == w.frame_identity && w.frame_identity == reinterpret_cast<uintptr_t>(frame) &&
				it->second.function_identity == w.function_identity && w.function_identity == reinterpret_cast<uintptr_t>(fn);
		}
		OP_Wait Get(const OP_Ticket& ticket, const void* frame, const void* fn)
		{
			auto& w = waits[ticket.stack_id];
			if (!Match(w, ticket, frame, fn)) {
				w = { ticket, ++serial, reinterpret_cast<uintptr_t>(frame), reinterpret_cast<uintptr_t>(fn) };
			}
			return w;
		}
	private:
		uint64_t serial{};
		std::unordered_map<uint32_t, OP_Wait> waits;
	};
}
