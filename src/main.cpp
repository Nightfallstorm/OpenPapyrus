#include "Version.h"
#include "hook/SaveEntry.h"
#include "RE/S/SendHUDMessage.h"
#include "hook/hooks.h"
#include "script/native/Papyrus.h"

#ifndef ENABLE_SKYRIM_VR
namespace
{
	namespace admission = OpenPapyrus::Admission;
	admission::SaveEntry saveEntry;

	bool SaveGame(void* manager, int32_t type, uint32_t flags, const char* name)
	{
		return saveEntry.Run(manager, type, flags, name);
	}

	void ReportDenied()
	{
		logger::warn("Save request declined before entering the save manager");
		if (auto* tasks = SKSE::GetTaskInterface()) {
			tasks->AddTask([] {
				RE::SendHUDMessage::ShowHUDMessage("Save skipped. Please try again.");
			});
		}
	}

	void InstallSaveEntry()
	{
		const REL::Relocation<> target{ REL::RelocationID(34818, 35727) };
		const auto installed = saveEntry.Install(reinterpret_cast<uint8_t*>(target.address()), SaveGame, ReportDenied,
			[](size_t n) -> void* {
				auto& trampoline = SKSE::GetTrampoline();
				return trampoline.free_size() >= n ? trampoline.allocate(n) : nullptr;
			}, [](uint8_t* dst, const uint8_t* data, size_t n, const uint8_t* expected) {
				return REL::safe_write(reinterpret_cast<uintptr_t>(dst), data, n, expected, n);
			}, admission::Flush);
		if (installed) {
			admission::probe.store([]() noexcept { return saveEntry.Intact(); });
			logger::info("Save admission installed at BGSSaveLoadManager::Save_Impl");
		} else {
			logger::warn("Save admission unavailable. Save_Impl entry or trampoline could not be verified");
		}
	}
}
#endif

void MessageHandler(SKSE::MessagingInterface::Message* a_message)
{
	switch (a_message->type) {
	case SKSE::MessagingInterface::kPreLoadGame:
	case SKSE::MessagingInterface::kNewGame:
	case SKSE::MessagingInterface::kPostLoad:
	case SKSE::MessagingInterface::kPostLoadGame:
		break;
	case SKSE::MessagingInterface::kPostPostLoad:
#ifndef ENABLE_SKYRIM_VR
		if (admission::probe.load() && !admission::Covered()) {
			logger::error("Save_Impl was replaced after installation. Save admission disabled");
			admission::probe.store(nullptr);
		}
#endif
		break;
	default:
		break;
	}
}

SKSEPluginInfo(
	.Version = {Project::Version::MAJOR, Project::Version::MINOR, Project::Version::PATCH},
	.Name = Project::NAME,
	.Author = Project::AUTHOR,
	.SupportEmail = "N/A",
	.StructCompatibility = SKSE::StructCompatibility::Independent,
	)

extern "C" DLLEXPORT const char* APIENTRY GetPluginVersion()
{
	return Project::Version::NAME.data();
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	auto logLevel = REX::ELogLevel::Info;
#ifdef _DEBUG
	logLevel = REX::ELogLevel::Debug;
#endif

	const auto initInfo = SKSE::InitInfo{
		.log = true,
		.logLevel = logLevel,
		.trampoline = true,
		.trampolineSize = 0x80 // Includes the save manager continuation and relay
	};
	SKSE::Init(a_skse, initInfo);

	// Read the runtime directly. `REL::Module` is a compile-time constant, so not reliable for runtime compatibility checks
	// Assumption is `1.4.18` for VR, `1.5.97` for SE, `1.6.XXX` for AE. Any other version is completely unsupported
	const bool runningVR = REL::Module::get().version()[1] == 4;
#ifdef EXCLUSIVE_SKYRIM_VR
	if (!runningVR) {
		SKSE::stl::report_and_fail("[OpenPapyrusVR] Detected a non-VR version of Skyrim for Open Papyrus VR! Please download the non-VR Open Papyrus version!");
	}
#else
	if (runningVR) {
		SKSE::stl::report_and_fail("[OpenPapyrus] Detected a VR version of Skyrim for Open Papyrus! Please download the VR Open Papyrus version!");
	}
#endif

	logger::info("DLL initialized");
	// TODO: Proper hooks setup
	hook::VirtualMachineCtorHook::Install();
	hook::SkyrimVMCtorHook::Install();
#ifndef ENABLE_SKYRIM_VR
	InstallSaveEntry();
#endif
#ifdef ENABLE_SKYRIM_VR
	hook::ReturnToMainMenuHook::Install();
#endif


	auto messaging = SKSE::GetMessagingInterface();
	messaging->RegisterListener(MessageHandler);

	const auto papyrus = SKSE::GetPapyrusInterface();
	papyrus->Register(Papyrus::Bind);

	return true;
}

// The `VirtualMachine` holds a different VTable layout in VR vs flat Skyrim. VR must be built alone, and flatrim must be built to support
// all non-VR versions
#if defined(ENABLE_SKYRIM_VR) && (defined(ENABLE_SKYRIM_SE) || defined(ENABLE_SKYRIM_AE))
#	error "Open Papyrus VR must be built for VR only"
#endif

#if !defined(ENABLE_SKYRIM_VR) && !(defined(ENABLE_SKYRIM_SE) && defined(ENABLE_SKYRIM_AE))
#	error "Open Papyrus without VR support must include both SE and AE"
#endif
