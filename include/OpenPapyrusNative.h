#pragma once

// Include after the CommonLib SDK. Only for live, retained IFunction pointers
// or functions borrowed from a VM callback. This is not a raw address probe.
#include <cstdint>
#include <cstring>
#include <RE/N/NativeFunctionBase.h>
#include <RE/RTTI.h>
#include <REX/W32/KERNEL32.h>

namespace OpenPapyrus::Native
{
	using Function = RE::BSScript::IFunction;
	using Base = RE::BSScript::NF_util::NativeFunctionBase;

	namespace detail
	{
		// Reject missing RTTI (/GR-), copied vtables and secondary subobjects
		// before asking either runtime to interpret MSVC x64 RTTI.
		inline void* Image(const void* p, std::size_t n) noexcept
		{
			REX::W32::MEMORY_BASIC_INFORMATION m{};
			if (!p || !REX::W32::VirtualQuery(p, &m, sizeof(m)) ||
				m.state != 0x1000 || m.type != 0x1000000 || (m.protect & 0x101) ||
				!(m.protect & 0xee) || m.regionSize < n ||
				reinterpret_cast<std::uintptr_t>(p) - reinterpret_cast<std::uintptr_t>(m.baseAddress) > m.regionSize - n) {
				return nullptr;
			}
			return m.allocationBase;
		}

		inline void* PrimaryImage(const Function* fn) noexcept
		{
			static_assert(sizeof(void*) == 8);
			std::uintptr_t table{};
			std::memcpy(&table, static_cast<const void*>(fn), sizeof(table));
			if (table < sizeof(void*) || table % alignof(void*)) {
				return nullptr;
			}
			auto slot = reinterpret_cast<const void*>(table - sizeof(void*));
			auto image = Image(slot, 2 * sizeof(void*));
			if (!image) {
				return nullptr;
			}
			const void* locator{};
			std::memcpy(&locator, slot, sizeof(locator));
			struct Locator { std::uint32_t signature, offset, ctor, type, hierarchy, self; } col{};
			if (Image(locator, sizeof(col)) != image) {
				return nullptr;
			}
			std::memcpy(&col, locator, sizeof(col));
			return col.signature == 1 && !col.offset && !col.ctor && col.type && col.hierarchy &&
				reinterpret_cast<std::uintptr_t>(locator) - reinterpret_cast<std::uintptr_t>(image) == col.self ?
				image : nullptr;
		}
	}

	[[nodiscard]] inline const Base* CheckedBase(const Function* fn) noexcept
	{
		if (!fn) {
			return nullptr;
		}
		const auto image = detail::PrimaryImage(fn);
		if (!image) {
			return nullptr;
		}
		// CommonLib emits RE::BSScript. Skyrim's descriptors are BSScript.
		// Global SKSE IFunction/NativeFunctionBase is a different hierarchy.
		auto base = dynamic_cast<const Base*>(fn);
		if (!base && image == reinterpret_cast<void*>(REX::W32::GetModuleHandleW(nullptr))) {
			base = skyrim_cast<const Base*>(fn);
		}
		return base && static_cast<const void*>(base) == static_cast<const void*>(fn) &&
			fn->GetIsNative() ? base : nullptr;
	}

	[[nodiscard]] inline Base* CheckedBase(Function* fn) noexcept
	{
		return const_cast<Base*>(CheckedBase(static_cast<const Function*>(fn)));
	}

	[[nodiscard]] inline std::uint32_t CanReplayVoid(const void* function) noexcept
	{
		const auto fn = static_cast<const Function*>(function);
		const auto base = CheckedBase(fn);
		return base && !base->GetIsLatent() &&
			fn->GetReturnType().GetRawType() == RE::BSScript::TypeInfo::RawType::kNone ? 1u : 0u;
	}
}
