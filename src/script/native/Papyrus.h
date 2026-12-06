#pragma once

namespace Papyrus
{
	#define BIND(a_method, ...) a_vm->RegisterFunction(#a_method##sv, script, a_method __VA_OPT__(, ) __VA_ARGS__)
	using VM = RE::BSScript::Internal::VirtualMachine;
	using StackID = RE::VMStackID;

	inline constexpr auto script = "PapyrusVM"sv;

	std::int32_t GetPapyrusVMVersion(RE::StaticFunctionTag*);

	StackID MyStackID(VM*, StackID, RE::StaticFunctionTag*);

	StackID ShallowClone(VM* a_vm, StackID a_id, RE::StaticFunctionTag*);

	bool Bind(VM* a_vm);
}
