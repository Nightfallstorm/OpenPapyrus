#pragma once
#include "../reference/BSScript/Internal/VirtualMachine.h"

namespace hook
{
	struct VirtualMachineCtorHook
	{
		// Replace the original `VirtualMachine` creation with our own
		static bool thunk(RE::BSTSmartPointer<Source::BSScript::IVirtualMachine>* instance,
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
			// TODO: VR validation
			auto target = REL::Relocation(REL::RelocationID(53108, 53919), REL::VariantOffset(0xB6F, 0xBA5, 0xBA2));
			// SkyrimVM::SkyrimVM <- constructor
			util::write_thunk_call<VirtualMachineCtorHook>(target.address());

			logger::info("VirtualMachineCtorHook hooked at address {:x}", target.address());
			logger::info("VirtualMachineCtorHook hooked at offset {:x}", target.offset());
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

	struct VirtualMachineSetWaitingOnLatentHook
	{
		// `SetWaitingOnLatent` called as part of `NativeFunctionBase` for latent vanilla functions
		// Capturing here means we get (AFAIK) 100% coverage on all VM logic, minus save/load logic
		// NOTE: This does not capture SKSE native latent functions, as those touch the VM directly
		static void thunk(Source::BSScript::Internal::VirtualMachine* a_vm, RE::VMStackID a_stackID)
		{
			return a_vm->SetWaitingForLatent(a_stackID);
		}

		static inline REL::Relocation<decltype(thunk)> func;


		static void Install()
		{
			if (!REL::Module::IsSE()) {
				return;
			}
			// TODO: AE/VR
			auto target = REL::Offset(0x12507F0 + 0xE2);
			// SkyrimVM::SkyrimVM <- constructor
			util::write_thunk_call<VirtualMachineSetWaitingOnLatentHook>(target.address());

			logger::info("VirtualMachineSetWaitingOnLatentHook hooked at address {:x}", target.address());
			logger::info("VirtualMachineSetWaitingOnLatentHook hooked at offset {:x}", target.offset());
		}
	};
}