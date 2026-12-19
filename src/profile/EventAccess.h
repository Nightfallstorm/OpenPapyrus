#pragma once
#include "../../include/OpenPapyrusAPI.h"
#include <cstdint>
#include <vector>
#include <memory>
#include <new>

namespace OpenPapyrus::Control
{
	// A link is scoped to one outgoing virtual call. A dispatch consumes it before any packing.
	struct Origin
	{
		uint64_t pc{}, handle{};
	};
	class EventScope
	{
	public:
		explicit EventScope(uint64_t pc = 0, uint64_t handle = 0) noexcept :
			origin(depth == 0 && pc ? Origin{ pc, handle } : Origin{})
		{
			++depth;
		}
		EventScope(const EventScope&) = delete;
		EventScope& operator=(const EventScope&) = delete;
		~EventScope() { --depth; }

		struct Link
		{
			Link(const EventScope& source, const void* owner, const void* receiverSlot, const void* callbackSlot) noexcept :
				origin(source.origin), vm(owner), receiver(receiverSlot), callback(callbackSlot), previous(pending)
			{
				pending = this;
			}
			Link(const Link&) = delete;
			Link& operator=(const Link&) = delete;
			~Link() { pending = previous; }
			Origin origin;
			const void* vm;
			const void* receiver;
			const void* callback;
			Link* previous;
		};

		// Called as the first operation of DispatchMethodCall1.
		static Origin Take(const void* vm, const void* receiver, const void* callback) noexcept
		{
			const auto link = pending;
			pending = nullptr;
			return depth == 1 && link && link->vm == vm && link->receiver == receiver &&
				link->callback == callback ? link->origin : Origin{};
		}
	private:
		inline static thread_local uint32_t depth{};
		inline static thread_local Link* pending{};
		Origin origin;
	};

	// Copy the list under a single guard. Destroy strong references after leaving the guard.
	template <class Ptr, class Policy>
	struct BindingSnapshot
	{
		explicit BindingSnapshot(Policy* p) : policy(p), empty(p->EmptyHandle()) {}
		BindingSnapshot(const BindingSnapshot&) = delete;
		BindingSnapshot& operator=(const BindingSnapshot&) = delete;
		~BindingSnapshot()
		{
			for (const auto& row : rows) {
				if (row.handle != empty) {
					policy->ReleaseHandle(row.handle);
				}
			}
		}

		template <class Object>
		void Add(Object* object, uint64_t handle, uint32_t source)
		{
			if (!object) {
				return;
			}
			retained.emplace_back(object);
			rows.push_back({ object, handle, source, 0 });
			if (handle != empty) {
				policy->PersistHandle(handle);
			}
		}

		template <class Map, class Queue>
		void Capture(uint32_t sources, Map& attached, Queue& cleanup)
		{
			if (sources & OP_ATTACHED) {
				for (const auto& [handle, scripts] : attached) {
					for (const auto& script : scripts) {
						Add(script.get(), handle, OP_ATTACHED);
					}
				}
			}
			if (sources & OP_CLEANUP) {
				for (const auto& object : cleanup) {
					if (object) {
						Add(object.get(), object->GetHandle(), OP_CLEANUP);
					}
				}
			}
		}

		Policy* policy;
		uint64_t empty;
		std::vector<Ptr> retained;
		std::vector<OP_Binding> rows;
	};
}
