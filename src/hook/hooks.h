#pragma once

#define USE_REFERENCE_VM false
#include "engine/VRPlayroom.h"

#if USE_REFERENCE_VM == true
#	include "../reference/BSScript/Internal/VirtualMachine.h"
#else
#	include "../engine/BSScript/Internal/VMInterface.h"
#	include "../engine/VM/OpenVM.h"
#endif

namespace hook
{
	struct VirtualMachineCtorHook
	{
		// Replace the original `VirtualMachine` creation with our own
		static bool thunk(
#if USE_REFERENCE_VM == true
			RE::BSTSmartPointer<Source::BSScript::IVirtualMachine>* instance,
#else
			RE::BSTSmartPointer<Engine::BSScript::IVirtualMachine>* instance,
#endif
			RE::BSScript::IVMSaveLoadInterface**       out_saveLoadInterface,
			RE::BSScript::IVMDebugInterface**          out_debugInterface,
			RE::BSScript::ErrorLogger*                 a_errorLogger,
			RE::BSScript::IMemoryPagePolicy*           a_memoryPagePolicy,
			RE::BSScript::IObjectHandlePolicy*         a_objectHandlePolicy,
			RE::BSScript::ObjectBindPolicy*            a_objectBindPolicy,
			RE::BSScript::IFreezeQuery*                a_freezeQuery,
			RE::BSScript::IStackCallbackSaveInterface* a_stackCallbackSaveInterface,
			RE::BSScript::IProfilePolicy*              a_profilePolicy,
			RE::BSScript::ISavePatcherInterface*       a_savePatcherInterface)
		{
			logger::info("Constructing replacement VM");
#if USE_REFERENCE_VM == true
			const auto vm = new Source::BSScript::Internal::VirtualMachine(
				a_errorLogger,
				a_memoryPagePolicy,
				a_objectHandlePolicy,
				a_objectBindPolicy,
				a_freezeQuery,
				a_stackCallbackSaveInterface,
				a_profilePolicy,
				a_savePatcherInterface);
#else
			const auto vm = new Engine::BSScript::Internal::VMInterface(
				a_errorLogger,
				a_memoryPagePolicy,
				a_objectHandlePolicy,
				a_objectBindPolicy,
				a_freezeQuery,
				a_stackCallbackSaveInterface,
				a_profilePolicy,
				a_savePatcherInterface);

			Engine::BSScript::Internal::OpenVM::CreateSingleton(vm);
#endif
			*instance = RE::BSTSmartPointer(vm);

			*out_saveLoadInterface = static_cast<RE::BSScript::IVMSaveLoadInterface*>(vm);
			*out_debugInterface = static_cast<RE::BSScript::IVMDebugInterface*>(vm);
			logger::info("VM replacement set!");
			return true;
		}

		static inline REL::Relocation<decltype(thunk)> func;

		static void Install()
		{
			REL::Relocation<> target;
			if (REL::Module::IsVR() || REL::Module::IsSE() || REL::Module::IsAtLeast({ 1, 7, 0, 0 })) {
				target = REL::Relocation(REL::RelocationID(53108, 53919), REL::VariantOffset(0xB6F, 0xBA5, 0xBA2));
			} else {
				// AE, but below AE 1.7. Different offset here
				target = REL::Relocation(REL::RelocationID(0, 53919), REL::VariantOffset(0x0, 0xB6D, 0x0));
			}

			// The hook replaces a CALL, so a target that is anything else means the offset is wrong for this game version
			util::verify_call_instruction(target.address());

			// SkyrimVM::SkyrimVM <- constructor
			util::write_thunk_call<VirtualMachineCtorHook>(target.address());

			logger::info("VirtualMachineCtorHook hooked at address {:x}", target.address());
			logger::info("VirtualMachineCtorHook hooked at offset {:x}", target.offset());
		}
	};

	struct SkyrimVMCtorHook
	{
		static RE::SkyrimVM* thunk(RE::SkyrimVM* a_skyrimVM);
		static inline REL::Relocation<decltype(thunk)> func;

		static void Install()
		{
			{
				REL::Relocation<> target;
				if (REL::Module::IsVR() || REL::Module::IsSE() || REL::Module::IsAtLeast({ 1, 6, 660, 0 })) {
					target = REL::Relocation(REL::RelocationID(35593, 36601), REL::VariantOffset(0x4D3, 0x5E4, 0x4F5));
				} else {
					// AE, targeted at 1.6.659 or below
					target = REL::Relocation(REL::RelocationID(0, 36601), REL::VariantOffset(0x0, 0x5C8, 0x0));
				}
				util::verify_call_instruction(target.address());
				util::write_thunk_call<SkyrimVMCtorHook>(target.address());

				logger::info("SkyrimVMCtorHook hooked at address {:x}", target.address());
				logger::info("SkyrimVMCtorHook hooked at offset {:x}", target.offset());
			}

			{
				const auto target = REL::Relocation(REL::VariantID(35827, 36798, 0x5C7060), REL::VariantOffset(0x60, 0x5E, 0x60));
				util::verify_call_instruction(target.address());
				util::write_thunk_call<SkyrimVMCtorHook>(target.address());

				logger::info("SkyrimVMCtorHook hooked at address {:x}", target.address());
				logger::info("SkyrimVMCtorHook hooked at offset {:x}", target.offset());
			}

		}
	};

#if USE_REFERENCE_VM == false
	// Grab Skyrim and any SKSE mod that does latent functions
	struct SetWaitingOnLatentHook
	{
		static void thunk(void* VM, VMStackID a_stackID);
		static void Install()
		{
			const auto target = REL::Relocation(REL::VariantID(98128, 104851, 0x1281200));

			SKSE::GetTrampoline().write_branch<5>(target.address(), &thunk);

			logger::info("SetWaitingOnLatentHook hooked at address {:x}", target.address());
			logger::info("SetWaitingOnLatentHook hooked at offset {:x}", target.offset());
		}
	};
#endif

	struct ReturnToMainMenuHook
	{
		static std::uint64_t thunk(std::uint64_t unk0, std::uint64_t unk1, std::uint64_t unk2, std::uint64_t unk3)
		{
			VR::ResetPlayroomEntered(); // reset hasEnteredPlayroom since we are returning to main menu
			return func(unk0, unk1, unk2, unk3);
		}

		static inline REL::Relocation<decltype(thunk)> func;

		static void Install()
		{
			if (!REL::Module::IsVR()) {
				return;
			}
			const REL::Relocation target{ RELOCATION_ID(52368, 0x0), REL::Offset(0x38) };

			util::write_thunk_call<ReturnToMainMenuHook>(target.address());

			logger::info("VRPlayroomScriptDisableMainMenuCallback hooked at address {:x}", target.address());
			logger::info("VRPlayroomScriptDisableMainMenuCallback hooked at offset {:X}", target.offset());
		}
	};
}