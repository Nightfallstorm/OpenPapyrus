#pragma once
#include <cstdint>
#include <intrin.h>
#include <type_traits>
#include <memory>
#include "../../include/OpenPapyrusAPI.h"

namespace OpenPapyrus::Control
{
	// A retained IFunction must actually implement the provider's ScriptFunction class.
	template <class Script, class Function>
	bool ScriptView(const Function* fn, OP_ScriptView* out)
	{
		const auto* script = fn->GetIsNative() ? nullptr : dynamic_cast<const Script*>(fn);
		if (!script) {
			return false;
		}
		*out = { std::addressof(script->descTable), std::addressof(script->instructions) };
		return true;
	}

	// Single attempt at CommonLib BSSpinLock's owner/count protocol.
	// Replace this adapter with SDK TryLock when available. No recursion.
	template <class Lock>
	class TryGuard
	{
	public:
		static bool Acquire(Lock& lock, uint32_t thread) noexcept
		{
			static_assert(sizeof(Lock) == 2 * sizeof(long) && alignof(Lock) >= alignof(long));
			auto words = reinterpret_cast<volatile long*>(&lock);
			if (_InterlockedCompareExchange(words + 1, 1, 0) == 0) {
				_InterlockedExchange(words, static_cast<long>(thread));
				return true;
			}
			return false;
		}
		TryGuard(Lock& lock, uint32_t thread) noexcept : value(lock), held(Acquire(lock, thread)) {}
		TryGuard(const TryGuard&) = delete;
		TryGuard& operator=(const TryGuard&) = delete;
		~TryGuard()
		{
			if (held) {
				value.Unlock();
			}
		}
		explicit operator bool() const noexcept { return held; }
	private:
		Lock& value;
		bool held{};
	};

	// Each acquired lock belongs to a distinct, caller-retained array. No allocation or retries.
	template <class Array, class Visit>
	bool VisitArrays(void* const* arrays, uint32_t count, uint32_t thread, Visit visit)
	{
		if (!arrays || !count) {
			return false;
		}
		struct Claims
		{
			void* const* list;
			uint32_t size{};
			~Claims()
			{
				while (size) {
					static_cast<Array*>(list[--size])->getLock().Unlock();
				}
			}
		} claims{ arrays };
		for (uint32_t i = 0; i < count; ++i) {
			auto* array = static_cast<Array*>(arrays[i]);
			if (!array) {
				return false;
			}
			auto& lock = array->getLock();
			if (!TryGuard<std::remove_reference_t<decltype(lock)>>::Acquire(lock, thread)) {
				return false;  // includes duplicates
			}
			++claims.size;
		}
		visit();
		return true;
	}

	// Caller holds type, reset and attached-script guards and a strong reference to each distinct object.
	template <class Object, class Visit>
	bool VisitGroup(void* const* objects, uint32_t count, Visit visit)
	{
		struct Claims
		{
			void* const* list;
			uint32_t size{};
			~Claims()
			{
				while (size) {
					static_cast<Object*>(list[--size])->UnlockPendingReset();
				}
			}
		} claims{ objects };
		for (uint32_t i = 0; i < count; ++i) {
			auto obj = static_cast<Object*>(objects[i]);
			uintptr_t expected = 0;
			constexpr uintptr_t pendingReset = 1;
			if (!obj || !obj->owningStack.compare_exchange_strong(expected, pendingReset)) {
				return false;
			}
			++claims.size;
			if (!obj->valid || !obj->constructed || !obj->initialized) {
				return false;
			}
		}
		visit();
		return true;
	}

	// A failed invocation can still have written a fallback None. Never authorize a new continuation from it.
	template <class Op>
	uint32_t ResumeFlags(Op op, int32_t write, bool failed, bool isVoid, bool forward)
	{
		if (failed) {
			return OP_CALL_FAILED;
		}
		const bool call = op == Op::kCALLMETHOD || op == Op::kCALLPARENT || op == Op::kCALLSTATIC;
		const bool assigned = write == OP_ASSIGNED && (call || op == Op::kPROPGET);
		if (!assigned && !(call && (write == OP_VOID_SLOT || write == OP_NO_DESTINATION))) {
			return 0;
		}
		uint32_t flags = call ? uint32_t(OP_CAN_EXIT) : 0u;
		if (assigned && isVoid) {
			flags |= OP_CAN_EXIT_VOID;
		}
		if (forward) {
			flags |= OP_CAN_FORWARD;
		}
		return flags;
	}

	// Decode a bounded, forward-only path in the already linked instruction stream.
	// All bit widths follow BSScript::ByteCode::Argument, including packed integers.
	template <class Op, class Reader>
	bool Forward(Reader probe, uint32_t position, uint32_t limit, uint32_t target,
		uint32_t expected, uint32_t local, uint32_t member, uint32_t jump, bool allowAssignment = false)
	{
		if (target <= position || target >= limit || local > 63 || member > 63 || jump > 63) {
			return false;
		}
		bool valid = true;
		auto read = [&](uint32_t width) -> uint64_t {
			if (!valid || width > limit - position) {
				valid = false;
				return 0;
			}
			position += width;
			return width ? probe.readRawBits(width) : 0;
		};
		auto skip = [&](bool requireWritable) {
			const auto type = read(3);
			if (requireWritable && type != 6 && type != 7) {
				valid = false;
				return;
			}
			switch (type) {
			case 0: break;
			case 1: case 2: read(62); break;
			case 3:
				if (!(read(6) & 32) && !(read(9) & 256)) {
					read(19);
				}
				break;
			case 4: read(32); break;
			case 5: read(1); break;
			case 6: read(local); break;
			case 7:
				if (read(member) < 2 && requireWritable) {
					valid = false;  // self and state
				}
				break;
			}
		};
		uint32_t meaningful = 0;
		for (uint32_t n = 0; n < 128 && valid && position <= target; ++n) {
			const auto hit = position == target;
			const auto op = static_cast<Op>(read(6));
			if (!valid || op > Op::kARRAY_RFINDELEMENT) {
				return false;
			}
			uint32_t operands = 3;
			switch (op) {
			case Op::kNOP: case Op::kJMP: operands = 0; break;
			case Op::kRETURN: case Op::kJMPT: case Op::kJMPF: operands = 1; break;
			case Op::kNOT: case Op::kINEG: case Op::kFNEG: case Op::kASSIGN:
			case Op::kCAST: case Op::kARRAY_CREATE: case Op::kARRAY_LENGTH: operands = 2; break;
			case Op::kCALLPARENT: case Op::kCALLMETHOD: case Op::kCALLSTATIC:
				operands = (op == Op::kCALLPARENT ? 2 : 3) + static_cast<uint32_t>(read(9));
				break;
			case Op::kARRAY_FINDELEMENT: case Op::kARRAY_RFINDELEMENT: operands = 4; break;
			default: break;
			}
			for (uint32_t i = 0; valid && i < operands; ++i) {
				skip(hit && op == Op::kASSIGN && !i);
			}
			if (op == Op::kJMP || op == Op::kJMPT || op == Op::kJMPF) {
				read(jump);
			}
			if (hit) {
				return valid && static_cast<uint32_t>(op) == expected &&
					(op == Op::kCALLMETHOD || op == Op::kCALLSTATIC || op == Op::kRETURN ||
						(allowAssignment && meaningful == 1 && op == Op::kASSIGN));
			}
			if (op != Op::kNOP) {
				++meaningful;
			}
		}
		return false;
	}
}
