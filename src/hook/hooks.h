#pragma once
#include "../reference/BSScript/Internal/VirtualMachine.h"

namespace hook
{
	/*struct VirtualMachineSwapHook
	{
		static auto constexpr trampolineHookCount = 6;
		static RE::SkyrimVM* thunk(RE::SkyrimVM* skyrimVM)
		{
			auto result = func(skyrimVM);
			logger::info("VirtualMachineSwapHook invoked!");
			// Swap the fully fleshed out skyrimVM with out own
			auto stubVM = new Source::BSScript::Internal::VirtualMachine();
			stubVM->IncRef();
			stubVM->IncRef();
			stubVM->IncRef();
			result->GetVMRuntimeData().impl->IncRef();
			result->GetVMRuntimeData().impl->IncRef();
			result->GetVMRuntimeData().impl->IncRef();
			result->GetVMRuntimeData().impl->IncRef();

			logger::info("VirtualMachineSwap created");
			result->GetVMRuntimeData().impl = RE::BSTSmartPointer(static_cast<RE::BSScript::IVirtualMachine*>(stubVM));
			logger::info("VirtualMachineSwapHook swapped!");
			return  result;
		}

		static inline REL::Relocation<decltype(thunk)> func;


		static void Install()
		{

			assert(REL::Module::IsSE());
			// SkyrimVM::SkyrimVM <- constructor
			const auto target = REL::Relocation(REL::Offset(0x5BEBF0 + 0x60));
			util::write_thunk_call<VirtualMachineSwapHook>(target.address());

			logger::info("VirtualMachineSwapHook hooked at address {:x}", target.address());
			logger::info("VirtualMachineSwapHook hooked at offset {:x}", target.offset());

			const auto target2 = REL::Relocation(REL::Offset(0x5B5490 + 0x4D3));
			util::write_thunk_call<VirtualMachineSwapHook>(target2.address());

			logger::info("VirtualMachineSwapHook2 hooked at address {:x}", target.address());
			logger::info("VirtualMachineSwapHook2 hooked at offset {:x}", target.offset());
		}
	};*/

	struct VirtualMachineCtorHook
	{
		// Replace the original `VirtualMachine` creation with our own
		static bool thunk(RE::BSTSmartPointer<RE::BSScript::IVirtualMachine>* instance,
			RE::BSScript::IVMSaveLoadInterface** out_saveLoadInterface,
			RE::BSScript::IVMDebugInterface** out_debugInterface,
			RE::BSScript::ErrorLogger* a_errorLogger,
			RE::BSScript::IMemoryPagePolicy* a_memoryPagePolicy,
			RE::BSScript::IObjectHandlePolicy* a_objectHandlePolicy,
			RE::BSScript::ObjectBindPolicy* a_objectBindPolicy,
			RE::BSScript::IFreezeQuery* a_freezeQuery,
			RE::BSScript::IStackCallbackSaveInterface* a_stackCallbackSaveInterface,
			RE::BSScript::IProfilePolicy* a_profilePolicy,
			RE::BSScript::ISavePatcherInterface* a_savePatcherInterface)
		{
			logger::info("Constructing replacement VM");
			const auto vm = new Source::BSScript::Internal::VirtualMachine(
				a_errorLogger,
				a_memoryPagePolicy,
				a_objectHandlePolicy,
				a_objectBindPolicy,
				a_freezeQuery,
				a_stackCallbackSaveInterface,
				a_profilePolicy,
				a_savePatcherInterface
			);

			// NOTE: Testing has shown, in vanilla Skyrim at least with a few seconds of scripts running, this only requires a valid `IVirtualMachine`* instance
			// VirtualMachine implements IVMSaveLoad/Object/Debug interface, and StatsEvent etc. Those are *not* required to
			// be inherited for the VirtualMachine replacement, but IVirtualMachine VFuncs of course require
			// a valid ptr to those interfaces when called upon. In other words, a simple `IVirtualMachine` instance
			// can implement these interfaces separately. Note the `out_saveLoadInterface` and `out_debugInterface` here
			// in this hook requires a way to get those instances for `SkyrimVM`
			*instance = RE::BSTSmartPointer(vm);

			*out_saveLoadInterface = static_cast<RE::BSScript::IVMSaveLoadInterface*>(vm);
			*out_debugInterface = static_cast<RE::BSScript::IVMDebugInterface*>(vm);
			logger::info("VM replacement set!");
			return true;
		}

		static inline REL::Relocation<decltype(thunk)> func;


		static void Install()
		{
			assert(REL::Module::IsSE());
			// SkyrimVM::SkyrimVM <- constructor
			if (REL::Module::IsSE()) {
				const auto target = REL::Relocation(REL::Offset(0x9204A0 + 0xB6F));
				util::write_thunk_call<VirtualMachineCtorHook>(target.address());

				logger::info("VirtualMachineCtorHook hooked at address {:x}", target.address());
				logger::info("VirtualMachineCtorHook hooked at offset {:x}", target.offset());
			} else if (REL::Module::IsAE()) {
				const auto target = REL::Relocation(REL::Offset(0x9D5760 + 0xBA5));
				util::write_thunk_call<VirtualMachineCtorHook>(target.address());

				logger::info("VirtualMachineCtorHook hooked at address {:x}", target.address());
				logger::info("VirtualMachineCtorHook hooked at offset {:x}", target.offset());
			}
		}
	};

	// Intercept internal error logger to keep in our own logs
	// TODO: Temporary hook for debugging
	struct ErrorLoggerHook
	{
		static void thunk([[maybe_unused]] void* logger, char* message, RE::BSScript::ErrorLogger::Severity a_severity)
		{
			logger::error("[Papyrus: {}] - {}", static_cast<int32_t>(a_severity), message);
			return func(logger, message, a_severity);
		}

		static inline REL::Relocation<decltype(thunk)> func;

		static constexpr auto idx = 0x1;
		static void Install()
		{
			assert(REL::Module::IsSE());
			util::write_vfunc<RE::SkyrimScript::Logger, ErrorLoggerHook>();

			logger::info("ErrorLoggerHook hooked");
		}
	};
}