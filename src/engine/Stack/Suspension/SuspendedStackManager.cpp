#include "SuspendedStackManager.h"

#include "../../VM/OpenVM.h"
#include "RE/B/BSTSmartPointer.h"
#include "RE/O/Object.h"
#include "RE/S/Stack.h"
#include "engine/VRPlayroom.h"

namespace
{
	// Checks if the object is free. This only guarantees free at this snapshot in time, it could be
	// re-locked right after this call returns
	bool IsObjectFreeToLock(const RE::BSTSmartPointer<Object>& a_object)
	{
		return !a_object->IsPendingReset() && a_object->GetOwningStack() == nullptr;
	}

	constexpr std::uint32_t kMaxWakeDepth = 50;

	thread_local std::uint32_t wakeDepth = 0;

	class WakeDepthScope final
	{
	public:
		WakeDepthScope() noexcept { ++wakeDepth; }
		~WakeDepthScope() { --wakeDepth; }

		WakeDepthScope(const WakeDepthScope&) = delete;
		WakeDepthScope& operator=(const WakeDepthScope&) = delete;
	};
}

SuspendedStackManager::SuspendedStackManager() = default;

void SuspendedStackManager::SuspendStack(const Internal::SuspendedStack& a_stack, const SuspendDetails& a_details)
{
	std::lock_guard lk(objectStacksLock);
	switch (a_details.reason) {
	case SuspendReason::kObjectInit:
		{
			if (a_details.object != nullptr) {
				auto it = objectInitStacks.find(a_details.object);
				if (it == objectInitStacks.end()) {
					it = objectInitStacks.emplace(a_details.object, std::queue<Internal::SuspendedStack>{}).first;
				}
				it->second.push(a_stack);
			} else {
				miscellaneousStacks.push(a_stack);
			}
			break;
		}
	case SuspendReason::kObjectFree:
		{
			if (a_details.object != nullptr) {
				auto it = objectWaitingStacks.find(a_details.object);
				if (it == objectWaitingStacks.end()) {
					it = objectWaitingStacks.emplace(a_details.object, std::queue<Internal::SuspendedStack>{}).first;
				}
				it->second.push(a_stack);
			} else {
				miscellaneousStacks.push(a_stack);
			}
			break;
		}
#ifdef ENABLE_SKYRIM_VR
	case SuspendReason::kWaitingPlayroomVR:
		{
			waitingPlayroomVRStacks.push(a_stack);
			break;
		}
#endif
	case SuspendReason::kOther:  // Fall through
	default:
		{
			miscellaneousStacks.push(a_stack);
			break;
		}
	}
	++totalSuspendedStacks;
}

void SuspendedStackManager::OnObjectFree(const BSTSmartPointer<Object>& a_object, bool a_callingFromTasklets)
{
	if (GetCurrentSuspendedStackCount() == 0) {
		// Fast path, return early
		return;
	}

	// In an extreme case, a suspended stack that resumes and completes on the spot would also invoke
	// `OnObjectFree`, resuming the next stack in line. Having 100+ of these stacks could recurse into a stack overflow
	// so this safety cap prevents that. We still see a 50x throughput compared to Vanilla with this cap, so the benefits are still
	// quite significant for those extreme cases
	if (wakeDepth >= kMaxWakeDepth) {
		return;
	}

	std::vector<Internal::SuspendedStack> stacksToResume;
	{
		std::lock_guard lk(objectStacksLock);
		if (!IsObjectFreeToLock(a_object)) {
			return;  // Object got re-locked during attempt to unsuspend, return early
		}

		bool initStacksWoken = false;
		auto objectEntries = objectInitStacks.find(a_object);
		if (a_object->initialized && objectEntries != objectInitStacks.end()) {
			initStacksWoken = true;
			while (!objectEntries->second.empty()) {
				stacksToResume.push_back(objectEntries->second.front());
				objectEntries->second.pop();
				--totalSuspendedStacks;
			}
			objectInitStacks.erase(objectEntries);
		}

		objectEntries = objectWaitingStacks.find(a_object);
		if (!initStacksWoken && objectEntries != objectWaitingStacks.end() && !objectEntries->second.empty()) {
			stacksToResume.push_back(objectEntries->second.front());
			objectEntries->second.pop();
			--totalSuspendedStacks;
			if (objectEntries->second.empty()) {
				objectWaitingStacks.erase(objectEntries);
			}
		}
	}

	const WakeDepthScope depthScope;
	for (auto& suspendedStack : stacksToResume) {
		Engine::BSScript::Internal::OpenVM::GetSingleton()->AttemptStackResume(suspendedStack, a_callingFromTasklets);
	}
}

void SuspendedStackManager::Update(bool a_callingFromTasklets)
{
	if (GetCurrentSuspendedStackCount() == 0) {
		// Fast path, return early
		return;
	}

	std::vector<Internal::SuspendedStack> stacksToResume;
	{
		std::lock_guard lk(objectStacksLock);

		for (auto it = objectInitStacks.begin(); it != objectInitStacks.end();) {
			auto& object = it->first;
			auto& stacks = it->second;
			if (object->initialized && IsObjectFreeToLock(object)) {
				while (!stacks.empty()) {
					stacksToResume.push_back(stacks.front());
					stacks.pop();
					--totalSuspendedStacks;
				}
				it = objectInitStacks.erase(it);
			} else {
				++it;
			}
		}

		for (auto it = objectWaitingStacks.begin(); it != objectWaitingStacks.end();) {
			auto& object = it->first;
			auto& stacks = it->second;
			if (IsObjectFreeToLock(object)) {
				stacksToResume.push_back(stacks.front());
				stacks.pop();
				--totalSuspendedStacks;
				if (stacks.empty()) {
					it = objectWaitingStacks.erase(it);
					continue;
				}
			}
			++it;
		}

		// Without budget checks, this gets a hard cap to prevent `Update` spikes
		static constexpr auto MAX_MISCELLANEOUS_STACKS_TO_TRY = 25;
		auto                  stacksPopped = 0;
		while (!miscellaneousStacks.empty() && stacksPopped < MAX_MISCELLANEOUS_STACKS_TO_TRY) {
			stacksToResume.push_back(miscellaneousStacks.front());
			miscellaneousStacks.pop();
			--totalSuspendedStacks;
			stacksPopped++;
		}

#ifdef ENABLE_SKYRIM_VR
		{
			if (!VR::IsPlayroomActive()) {
				auto playroomStacksPopped = 0;
				while (!waitingPlayroomVRStacks.empty() && playroomStacksPopped < MAX_MISCELLANEOUS_STACKS_TO_TRY) {
					stacksToResume.push_back(waitingPlayroomVRStacks.front());
					waitingPlayroomVRStacks.pop();
					--totalSuspendedStacks;
					playroomStacksPopped++;
				}
			}
		}
#endif
	}

	for (auto& suspendedStack : stacksToResume) {
		Engine::BSScript::Internal::OpenVM::GetSingleton()->AttemptStackResume(suspendedStack, a_callingFromTasklets);
	}
}

std::vector<Internal::SuspendedStack> SuspendedStackManager::ExtractAllSuspendedStacks()
{
	std::vector<Internal::SuspendedStack> allSuspendedStacks;
	{
		std::lock_guard lk(objectStacksLock);
		for (auto& [object, stacks] : objectInitStacks) {
			while (!stacks.empty()) {
				allSuspendedStacks.push_back(stacks.front());
				stacks.pop();
				--totalSuspendedStacks;
			}
		}
		objectInitStacks.clear();

		for (auto& [object, stacks] : objectWaitingStacks) {
			while (!stacks.empty()) {
				allSuspendedStacks.push_back(stacks.front());
				stacks.pop();
				--totalSuspendedStacks;
			}
		}
		objectWaitingStacks.clear();

		while (!miscellaneousStacks.empty()) {
			allSuspendedStacks.push_back(miscellaneousStacks.front());
			miscellaneousStacks.pop();
			--totalSuspendedStacks;
		}
		miscellaneousStacks = {};

#ifdef ENABLE_SKYRIM_VR
		while (!waitingPlayroomVRStacks.empty()) {
			allSuspendedStacks.push_back(waitingPlayroomVRStacks.front());
			waitingPlayroomVRStacks.pop();
			--totalSuspendedStacks;
		}
#endif
	}
	return allSuspendedStacks;
}

std::uint32_t SuspendedStackManager::GetCurrentSuspendedStackCount() const
{
	return totalSuspendedStacks.load(std::memory_order_relaxed);
}