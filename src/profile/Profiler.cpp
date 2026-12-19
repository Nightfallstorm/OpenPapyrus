#define OP_BUILD_PROVIDER
#include "Profiler.h"
#include "Control.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include "SaveAdmission.h"
#include <windows.h>

bool OpenPapyrus::Admission::Flush(void* code, size_t size) noexcept
{
	return FlushInstructionCache(GetCurrentProcess(), code, size) != 0;
}

namespace OpenPapyrus::Profile
{
	namespace
	{
		struct Stream
		{
			uint64_t token{};
			uint64_t lost{};
			uint32_t kinds{};
			std::string script;
			std::string function;
			std::vector<OP_Event> queue;
			size_t head{};
			size_t count{};

			void Push(const OP_Event& e) noexcept
			{
				if (!(kinds & e.kind) || (!script.empty() && _stricmp(script.c_str(), e.script)) ||
					(!function.empty() && _stricmp(function.c_str(), e.function))) {
					return;
				}
				if (count == queue.size()) {
					++lost;
					return;
				}
				queue[(head + count) % queue.size()] = e;
				++count;
			}
		};

		// Only the producer takes VM locks. Consumers never call the VM under this lock.
		std::mutex gate;
		std::atomic<const void*> owner{};
		std::array<Stream, 32> streams;
		using Key = std::pair<uint32_t, uint32_t>;
		std::map<Key, OP_Event> active;
		uint64_t nextToken{}, nextCall{}, sequence{}, generation{ 1 };

		void Refresh() noexcept
		{
			uint32_t mask = 0;
			for (const auto& s : streams) {
				mask |= s.kinds;
			}
			if (!(mask & ~uint32_t(OP_ATTEMPT))) {
				active.clear();
			}
			interests.store(mask, std::memory_order_release);
		}

		void Publish(OP_Event& e) noexcept
		{
			e.sequence = ++sequence;
			e.timestamp_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
			e.thread_id = GetCurrentThreadId();
			for (auto& stream : streams) {
				stream.Push(e);
			}
		}

		uint64_t Subscribe(const OP_Filter* f) noexcept
		{
			if (!f || !f->kinds || (f->kinds & ~uint32_t(OP_ALL)) || !f->capacity || f->capacity > 65536 ||
				(f->script && std::strlen(f->script) >= 128) || (f->function && std::strlen(f->function) >= 128)) {
				return 0;
			}
			try {
				Stream pending;
				pending.kinds = f->kinds;
				pending.script = f->script ? f->script : "";
				pending.function = f->function ? f->function : "";
				pending.queue.resize(f->capacity);
				std::lock_guard lock(gate);
				for (auto& s : streams) {
					if (!s.token) {
						pending.token = ++nextToken;
						s = std::move(pending);
						Refresh();
						return s.token;
					}
				}
			} catch (...) {}
			return 0;
		}

		uint32_t Unsubscribe(uint64_t token) noexcept
		{
			Stream retired;
			std::lock_guard lock(gate);
			for (auto& s : streams) {
				if (token && s.token == token) {
					retired = std::move(s);
					s = {};
					Refresh();
					return 1;
				}
			}
			return 0;
		}

		uint32_t Read(uint64_t token, OP_Event* out, uint32_t capacity, uint64_t* lost) noexcept
		{
			if (!token || (!out && capacity)) {
				return UINT32_MAX;
			}
			std::lock_guard lock(gate);
			for (auto& s : streams) {
				if (s.token != token) {
					continue;
				}
				const auto n = (std::min)(capacity, static_cast<uint32_t>(s.count));
				for (uint32_t i = 0; i < n; ++i) {
					out[i] = s.queue[s.head];
					s.head = (s.head + 1) % s.queue.size();
				}
				s.count -= n;
				if (lost) {
					*lost = s.lost;
				}
				return n;
			}
			return UINT32_MAX;
		}

		uint32_t OwnsVM(const void* vm) noexcept
		{
			return vm && vm == owner.load(std::memory_order_acquire);
		}

		const OP_API api{ OP_ABI_V1, sizeof(OP_API), OP_CAP_PROFILE | OP_CAP_FILTERS | OP_CAP_STACK_WAITS,
			Subscribe, Read, Unsubscribe, OwnsVM };
	}

	void SetVM(const void* vm) noexcept
	{
		owner.store(vm, std::memory_order_release);
	}

	void Reset() noexcept
	{
		std::lock_guard lock(gate);
		for (auto& [key, e] : active) {
			e.kind = OP_RETURN;
			e.reason = OP_RESET;
			Publish(e);
		}
		active.clear();
		++generation;
	}

	void Record(uint32_t kind, uint32_t stack, uint32_t depth, uint32_t reason,
		const char* script, const char* state, const char* function, bool native) noexcept
	{
		std::lock_guard lock(gate);
		if (!Enabled()) {
			return;
		}
		const Key key{ stack, depth };
		if (kind == OP_ATTEMPT || kind == OP_ENTER) {
			OP_Event e{};
			e.kind = kind;
			e.stack_id = stack;
			e.depth = depth;
			e.generation = generation;
			e.flags = native ? OP_NATIVE : 0;
			auto copy = [&](char (&dest)[128], const char* src) {
				if (src) {
					const size_t length = std::strlen(src);
					if (length >= sizeof(dest)) {
						e.flags |= OP_TRUNCATED;
					}
					std::memcpy(dest, src, (std::min)(length, sizeof(dest) - 1));
				}
			};
			copy(e.script, script);
			copy(e.state, state);
			copy(e.function, function);
			if (depth > 1) {
				const auto parent = active.find({ stack, depth - 1 });
				if (parent != active.end()) {
					e.parent_id = parent->second.call_id;
				}
			}
			if (kind == OP_ENTER) {
				e.call_id = ++nextCall;
				try {
					auto [it, inserted] = active.try_emplace(key, e);
					if (!inserted) {
						it->second.kind = OP_RETURN;
						it->second.reason = OP_ABORT;
						Publish(it->second);
						it->second = e;
					}
				} catch (...) {
					for (auto& s : streams) {
						if (s.token) {
							++s.lost;
						}
					}
					return;
				}
			}
			Publish(e);
			return;
		}

		const auto it = active.find(key);
		if (it == active.end()) {
			return; // A subscriber may arrive mid-call or after a saved stack was restored.
		}
		auto& e = it->second;
		if ((kind == OP_RESUME && e.kind != OP_SUSPEND) || (kind == OP_SUSPEND && e.kind == OP_SUSPEND)) {
			return;
		}
		e.kind = kind;
		e.reason = reason;
		Publish(e);
		if (kind == OP_RETURN) {
			active.erase(it);
		}
	}
}

extern "C" __declspec(dllexport) const OP_API* GetOpenPapyrusAPI(uint32_t abi)
{
	if (abi == OP_ABI_V3) {
		return OpenPapyrus::Control::Table(OpenPapyrus::Lifecycle::Table(OpenPapyrus::Profile::api));
	}
	if (abi == OP_ABI_V2) {
		return OpenPapyrus::Lifecycle::Table(OpenPapyrus::Profile::api);
	}
	return abi == OP_ABI_V1 ? &OpenPapyrus::Profile::api : nullptr;
}
