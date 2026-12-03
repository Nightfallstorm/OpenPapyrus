#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMMNOSOUND

#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

using namespace std::literals;

/* Debugging purposes, validates if/when a call occurs so we know either
* - During a crash: If a suspected call was made
* - During Reverse Engineering: If a call was made, to verify the logic ran normally
*/
#define TRACK_CALL() logger::info("Received call from {}", __FUNCSIG__);

#define BREADCRUMB_WITH_DATA(data) logger::info("BREADCRUMB {} : Line {} : Data \"{}\"", __FILE_NAME__, __LINE__, data);
#define BREADCRUMB() logger::info("BREADCRUMB {} : Line {}", __FUNCSIG__, __LINE__);

namespace util
{
	using namespace SKSE::stl;

	void asm_replace(std::uintptr_t a_from, std::size_t a_size, std::uintptr_t a_to);

	template <class T>
	void asm_replace(std::uintptr_t a_from)
	{
		asm_replace(a_from, T::size, reinterpret_cast<std::uintptr_t>(T::func));
	}

	inline void verify_call_instruction(std::uintptr_t a_address)
	{
		constexpr std::uint8_t kCallRel32 = 0xE8;

		const auto opcode = *reinterpret_cast<const std::uint8_t*>(a_address);
		if (opcode != kCallRel32) {
			report_and_fail(std::format("[PapyrusNative] Invalid offset found Skyrim version ({}). Please report this to the mod author!",
				REL::Module::get().version().string(".")));
		}
	}

	template <class T>
	void write_thunk_call(std::uintptr_t a_src)
	{
		auto& trampoline = SKSE::GetTrampoline();
		T::func = trampoline.write_call<5>(a_src, T::thunk);
	}

	template <class F, size_t offset, class T>
	void write_vfunc()
	{
		REL::Relocation<std::uintptr_t> vtbl{ F::VTABLE[offset] };
		T::func = vtbl.write_vfunc(T::idx, T::thunk);
	}

	template <class F, class T>
	void write_vfunc()
	{
		write_vfunc<F, 0, T>();
	}

	inline std::string as_string(std::string_view a_view)
	{
		return { a_view.data(), a_view.size() };
	}
}

#define DLLEXPORT __declspec(dllexport)