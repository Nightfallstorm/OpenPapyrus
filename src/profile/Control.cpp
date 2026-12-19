#include "Control.h"
#include "SaveAdmission.h"
#if __has_include(<RE/N/NativeFunctionBase.h>)
# include "../../include/OpenPapyrusNative.h"
#endif
#include <exception>
#include <mutex>

namespace OpenPapyrus::Control
{
	namespace
	{
		struct Slot
		{
			OP_Controller controller{};
			uint64_t token{}, pins{};
			bool closing{};
		};
		std::mutex gate;
		std::array<Slot, 32> slots;
		uint64_t serial{};
		std::atomic<decltype(OP_API_V3::visit_group)> visitor{};
		std::atomic<decltype(OP_API_V3::snapshot)> reader{};
		std::atomic<decltype(OP_API_V3::with_stack)> finder{};
		std::atomic<decltype(OP_API_V3::visit_bindings)> bindings{};

		std::atomic<decltype(OP_API_V3::script_view)> scriptView{};
		std::atomic<decltype(OP_API_V3::visit_metadata)> metadataVisit{};
		std::atomic<decltype(OP_API_V3::visit_arrays)> arrayVisit{};
		thread_local bool insideVisit{};

		std::atomic<decltype(OP_API_V3::visit_stacks)> stacksVisit{};
		std::atomic<decltype(OP_API_V3::return_latent)> latentReturn{};

		struct VisitScope
		{
			VisitScope() noexcept { insideVisit = true; }
			~VisitScope() { insideVisit = false; }
		};

		uint32_t Stacks(const void* vm, const OP_Ticket* tickets, uint32_t count, OP_StacksVisit fn, void* ctx) noexcept
		{
			const auto read = stacksVisit.load();
			if (!vm || ((tickets == nullptr) != (count == 0)) || !fn || !read) {
				return OP_ACCESS_INVALID;
			}
			if (insideVisit) {
				return OP_ACCESS_BUSY;
			}
			VisitScope scope;
			return read(vm, tickets, count, fn, ctx);
		}

		uint32_t Complete(const void* vm, const OP_Wait* wait, const void* value) noexcept
		{
			const auto complete = latentReturn.load();
			if (!vm || !wait || !wait->serial || !value || !complete) {
				return OP_ACCESS_INVALID;
			}
			if (insideVisit) {
				return OP_ACCESS_BUSY;
			}
			const auto copy = *wait;
			return complete(vm, &copy, value);
		}

		uint32_t View(const void* vm, const void* fn, OP_ScriptView* out) noexcept
		{
			if (!out) {
				return 0;
			}
			*out = {};
			const auto read = scriptView.load();
			return vm && fn && read ? read(vm, fn, out) : 0;
		}

		uint32_t Metadata(const void* vm, OP_MetadataVisit fn, void* ctx) noexcept
		{
			const auto visit = metadataVisit.load();
			if (!vm || !fn || !visit) {
				return OP_ACCESS_INVALID;
			}
			if (insideVisit) {
				return OP_ACCESS_BUSY;
			}
			VisitScope scope;
			return visit(vm, fn, ctx);
		}

		uint32_t Arrays(const void* vm, void* const* arrays, uint32_t count, OP_GroupVisit fn, void* ctx) noexcept
		{
			const auto visit = arrayVisit.load();
			if (insideVisit || !vm || !arrays || !count || !fn || !visit) {
				return 0;
			}
			VisitScope scope;
			return visit(vm, arrays, count, fn, ctx);
		}

		uint32_t Resources(const void* vm, void* const* objects, uint32_t n, void* const* arrays, uint32_t m,
			OP_ResourceVisit fn, void* ctx) noexcept
		{
			const auto group = visitor.load();
			const auto claim = arrayVisit.load();
			if (insideVisit || !vm || !objects || !n || !arrays || !m || !fn || !group || !claim) {
				return 0;
			}
			VisitScope scope;
			struct Request
			{
				const void* vm;
				void* const* arrays;
				uint32_t count;
				decltype(OP_API_V3::visit_arrays) claim;
				OP_ResourceVisit visit;
				void* context;
				void* const* objects;
				uint32_t size;
				uint32_t accepted{};
			} request{ vm, arrays, m, claim, fn, ctx, objects, n };
			const auto held = group(vm, objects, n, [](void* data, void* const*, uint32_t) {
				auto& outer = *static_cast<Request*>(data);
				outer.accepted = outer.claim(outer.vm, outer.arrays, outer.count, [](void* opaque, void* const* list, uint32_t count) {
					const auto& inner = *static_cast<Request*>(opaque);
					inner.visit(inner.context, inner.objects, inner.size, list, count);
				}, data);
			}, &request);
			return held && request.accepted;
		}

		uint32_t Bindings(const void* vm, uint32_t sources, OP_BindingVisit visit, void* context) noexcept
		{
			const auto enumerate = bindings.load();
			if (insideVisit || !enumerate || !vm || !visit || !sources || (sources & ~uint32_t(OP_ATTACHED | OP_CLEANUP))) {
				return 0;
			}
			return enumerate(vm, sources, visit, context);
		}

		uint64_t Register(const OP_Controller* c) noexcept
		{
			if (!c || c->size < sizeof(*c) || !c->points || (c->points & ~uint32_t(OP_POINTS)) ||
				!c->select || !c->settle) {
				return 0;
			}
			std::lock_guard lock(gate);
			for (auto& slot : slots) {
				if (!slot.token) {
					slot = { *c, ++serial };
					points.fetch_or(c->points, std::memory_order_release);
					return slot.token;
				}
			}
			return 0;
		}

		uint32_t Release(uint64_t id) noexcept
		{
			std::lock_guard lock(gate);
			for (auto& slot : slots) {
				if (id && slot.token == id) {
					slot.closing = true;
					uint32_t mask{};
					for (const auto& s : slots) {
						if (!s.closing) {
							mask |= s.controller.points;
						}
					}
					points.store(mask, std::memory_order_release);
					if (slot.pins) {
						return OP_BUSY;
					}
					slot = {};
					return OP_DRAINED;
				}
			}
			return OP_UNKNOWN;
		}

		void Unpin(uint64_t id) noexcept
		{
			std::lock_guard lock(gate);
			for (auto& s : slots) {
				if (s.token == id) {
					--s.pins;
					return;
				}
			}
		}

		uint32_t Group(const void* vm, void* const* objects, uint32_t count, OP_GroupVisit fn, void* ctx) noexcept
		{
			const auto visit = visitor.load();
			if (insideVisit || !visit || !vm || !objects || !count || !fn) {
				return 0;
			}
			VisitScope scope;
			return visit(vm, objects, count, fn, ctx);
		}

		uint32_t Visit(const void* vm, void* obj, OP_Visit fn, void* ctx) noexcept
		{
			struct Single { OP_Visit visit; void* context; } single{ fn, ctx };
			if (!obj || !fn) {
				return 0;
			}
			return Group(vm, &obj, 1, [](void* p, void* const* list, uint32_t) {
				const auto& one = *static_cast<Single*>(p);
				one.visit(one.context, list[0]);
			}, &single);
		}

		uint32_t WithStack(const void* vm, uint32_t id, OP_StackVisit fn, void* ctx) noexcept
		{
			const auto find = finder.load();
			return !insideVisit && find && vm && fn && Lifecycle::Enabled(OP_TERMINAL) ? find(vm, id, fn, ctx) : 0;
		}

		bool ValidRedirect(const OP_Site& site, const OP_Choice& choice) noexcept
		{
			const auto kind = choice.target_kind ? choice.target_kind :
				(choice.static_type ? uint32_t(OP_STATIC) : site.kind);
			if (kind < OP_MEMBER || kind > OP_SETTER || (choice.args && choice.count > 511)) {
				return false;
			}
			const auto count = choice.args ? choice.count : site.count;
			if ((kind == OP_GETTER && count) || (kind == OP_SETTER && count != 1)) {
				return false;
			}
			if (kind == OP_STATIC) {
				if (choice.receiver || (!choice.static_type && (site.kind != OP_STATIC || !site.type))) {
					return false;
				}
			} else if (choice.static_type || (!choice.receiver && (kind != site.kind || !site.self))) {
				return false;
			}
			return choice.receiver || choice.static_type || choice.args || (choice.name && *choice.name);
		}

		uint32_t Snapshot(const void* vm, const void* stack, uint32_t id, OP_VMSnapshot* out) noexcept
		{
			const auto read = reader.load();
			return !insideVisit && read && vm && out ? read(vm, stack, id, out) : 0;
		}
	}

	void Install(decltype(OP_API_V3::visit_group) visit, decltype(OP_API_V3::snapshot) snapshot, decltype(OP_API_V3::with_stack) find,
		decltype(OP_API_V3::visit_bindings) enumerate) noexcept
	{
		visitor.store(visit);
		reader.store(snapshot);
		finder.store(find);
		bindings.store(enumerate);
	}

	void InstallAccess(decltype(OP_API_V3::script_view) view, decltype(OP_API_V3::visit_metadata) metadata,
		decltype(OP_API_V3::visit_arrays) arrays) noexcept
	{
		scriptView.store(view);
		metadataVisit.store(metadata);
		arrayVisit.store(arrays);
	}

	void InstallStacks(decltype(OP_API_V3::visit_stacks) visit, decltype(OP_API_V3::return_latent) complete) noexcept
	{
		stacksVisit.store(visit);
		latentReturn.store(complete);
	}

	const OP_API* Table(const OP_API* v2) noexcept
	{
		static const auto api = [v2] {
			OP_API_V3 table{ *reinterpret_cast<const OP_API_V2*>(v2), Register, Release, Visit, Snapshot, Group, WithStack, Bindings,
				View, Metadata, Arrays, Resources, Stacks, Complete, nullptr, nullptr, nullptr, OP_CAP2_CPU_SLICE };
#if __has_include(<RE/N/NativeFunctionBase.h>)
			// The standalone queue/stack test provider has no game SDK.
			table.can_replay_void = Native::CanReplayVoid;
			table.v2.base.capabilities |= OP_CAP_CHECKED_REPLAY;
#endif
			table.v2.listen = Lifecycle::ListenScopes;
			table.v2.base.abi = OP_ABI_V3;
			table.v2.base.size = sizeof(table);
			table.v2.base.capabilities |= OP_CAP_RESOLVE | OP_CAP_RECEIVER | OP_CAP_NATIVE_GATE |
				OP_CAP_COMPLETION | OP_CAP_OBJECT_VISIT | OP_CAP_VM_SNAPSHOT | OP_CAP_VM_SCOPES | OP_CAP_SAVE_CHECK |
				OP_CAP_TARGET_KIND | OP_CAP_OBJECT_GROUP | OP_CAP_WITH_STACK | OP_CAP_RECEIVER_ORIGIN | OP_CAP_BINDINGS |
				OP_CAP_CHECKED_RESUME | OP_CAP_SCRIPT_VIEW | OP_CAP_METADATA | OP_CAP_ARRAYS | OP_CAP_RESOURCES |
				OP_CAP_STACK_VIEWS | OP_CAP_LATENT_RETURN | OP_CAP_VM_CHECKPOINTS | OP_CAP_PROFILE_ENTRY;
			return table;
		}();
		// Earlier probes may have cached the base table before SKSE installed the guard.
		// Neither table is modified after publication.
		static const auto guarded = [] {
			auto table = api;
			table.v2.base.capabilities |= OP_CAP_SAVE_ADMISSION;
			table.begin_change = Admission::Begin;
			table.end_change = Admission::End;
			return table;
		}();
		return Admission::Covered() ? &guarded.v2.base : &api.v2.base;
	}

	uint32_t Decision::Select(OP_Site& site, void* output) noexcept
	{
		if (token || !Enabled(site.point)) {
			return OP_PASS;
		}
		site.ticket.generation = Lifecycle::Generation();
		if (site.stack && Lifecycle::Enabled(OP_TERMINAL) &&
			!Lifecycle::Identify(site.stack, site.ticket.stack_id, &site.ticket)) {
			return OP_PASS;
		}
		// Use increasing registration IDs, even when slots are recycled. Pin only the active callback.
		uint64_t cursor{}, limit{};
		for (;;) {
			{
				std::lock_guard lock(gate);
				if (!cursor) {
					limit = serial;
				}
				Slot* next{};
				for (auto& s : slots) {
					if (!s.closing && (s.controller.points & site.point) && s.token > cursor &&
						s.token <= limit && (!next || s.token < next->token)) {
						next = &s;
					}
				}
				if (!next) {
					return OP_PASS;
				}
				++next->pins;
				cursor = next->token;
				owner = next->controller;
			}
			choice = {};
			choice.output = output;
			const auto action = owner.select(owner.context, &site, &choice);
			if (action == OP_PASS || site.point == OP_LOAD_READY ||
				(site.point == OP_SAVE_READY && action != OP_DENY_SAVE)) {
				Unpin(cursor);
				continue;
			}
			exceptions = std::uncaught_exceptions();
			token = cursor;
			if ((action == OP_TRACK && site.point != OP_SAVE_CHECK) ||
				((site.point == OP_CODE || site.point == OP_RAW) &&
					(action == OP_FAIL_CALL || (action == OP_HANDLE && output) ||
						(action == OP_REDIRECT && ValidRedirect(site, choice)))) ||
				((site.point == OP_SAVE_CHECK || site.point == OP_SAVE_READY) && action == OP_DENY_SAVE) ||
				(site.point == OP_BEFORE_NATIVE && (action == OP_HOLD || action == OP_REPLAY_VOID)) ||
				(site.point == OP_RECEIVER && action == OP_SKIP && !site.callback)) {
				return action;
			}
			Settle(OP_ROLLBACK);
			return OP_PASS;
		}
	}

	uint32_t Decision::Settle(uint32_t outcome, int32_t result, const OP_Site* caller) noexcept
	{
		if (!token) {
			return OP_CONTINUE;
		}
		const auto id = token;
		token = 0;
		const auto resume = owner.settle(owner.context, choice.cookie, outcome, result, caller);
		Unpin(id);
		return resume;
	}

	Decision::~Decision()
	{
		Settle(std::uncaught_exceptions() > exceptions ? OP_UNWIND : OP_ROLLBACK);
	}
}
