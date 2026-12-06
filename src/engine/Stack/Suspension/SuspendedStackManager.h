#pragma once
#include "PCH.h"

#include <mutex>
#include <queue>
#include <unordered_map>
#include <vector>

namespace Engine::BSScript::Internal
{
	class VirtualMachine;
	class CodeTasklet;
}

// DIVERGENCE: Event-based stack suspension. Vanilla parks every stack that cannot continue in one queue and retries all of them once per `Update`, within a
// budget, so a stack waiting for an object lock gets its next attempt a frame after the lock was freed at the earliest, and almost all of those retries fail again
/*
 * This manager parks stacks by what they are waiting on instead:
 *  - Waiting for an object to be initialized: parked under that object, woken together once it is initialized and free
 *  - Waiting for another stack's lock on an object: parked under that object, woken one at a time in arrival order as the lock frees
 *  - Anything else (out of memory, native retry request, initializer stacks): parked in a list that is retried every `Update`, like vanilla
 *
 * Wakes are events. Every `AttemptFunctionCall`/`AttemptFunctionReturn` finishes by checking the objects whose lock it may have released, and calls
 * `OnObjectFree` for each free one, so a waiting stack can resume as soon as the lock frees (including on a tasklet worker, without waiting for a frame).
 * The `Update` sweep is the safety net: it re-checks every parked object and catches releases we cannot see, such as latent natives from the game or other
 * plugins calling `SetWaitingForLatent`, a pending reset being unlocked, or an initialization that finished without an event. Those cost up to a frame.
 *
 * Parked stacks keep the same state and `SuspendedStack` record as vanilla, so the vanilla save logic can still read them. `ExtractAllSuspendedStacks` hands
 * every parked stack back (the VM puts them into the original suspend queues before `SaveGame`, and clears the manager on `DropAllRunningData`).
 */

using namespace RE;
using namespace RE::BSScript;

// Why a stack is suspended, which decides where the manager parks it and what wakes it
enum class SuspendReason
{
	kObjectInit,  // The object in the details is not initialized yet. Wakes when it is initialized and its lock is free
	kObjectFree,  // Another stack holds the lock of the object in the details. Wakes when that lock is free
#ifdef ENABLE_SKYRIM_VR
	kWaitingPlayroomVR,  // VR-only. Player is in the playroom, and this stack is not a vrplayroom script
#endif
	kOther  // Nothing to key on. Retried every `Update` like vanilla
};

class SuspendedStackManager
{
public:
	struct SuspendDetails
	{
		SuspendReason           reason;
		BSTSmartPointer<Object> object{};
	};
	explicit SuspendedStackManager(Engine::BSScript::Internal::VirtualMachine* a_vm);

	~SuspendedStackManager() = default;

	SuspendedStackManager(const SuspendedStackManager&) = delete;
	SuspendedStackManager(SuspendedStackManager&&) = delete;
	SuspendedStackManager& operator=(const SuspendedStackManager&) = delete;
	SuspendedStackManager& operator=(SuspendedStackManager&&) = delete;

	/**
	 * Parks a stack until what it is waiting on happens. The caller sets the stack's waiting state before calling.
	 * @param a_stack The suspended stack that waits
	 * @param a_details Why the stack is suspending, and on which object. A reason that needs an object but has none (or `kOther`)
	 * parks the stack in the list that is retried every `Update`, like vanilla
	 */
	void SuspendStack(const Internal::SuspendedStack& a_stack, const SuspendDetails& a_details);

	/**
	 * Wakes the stacks parked under an object after the object's lock may have been released. Does nothing if nothing is
	 * parked, or the object is locked again (including a pending reset). If it is free, wakes all of its init waiters when it is
	 * initialized, or the next lock waiter in line. The stacks resume outside the manager's lock.
	 * @param a_object The object that may have become free
	 * @param a_callingFromTasklets Whether the calling thread is running a tasklet. The woken stacks resume in the same mode, so a tasklet
	 * worker never runs a non-tasklet native, and pushes each stack's own tasklet to continue (see `VirtualMachine::AttemptStackResume`)
	 */
	void OnObjectFree(const BSTSmartPointer<Object>& a_object, bool a_callingFromTasklets);

	/**
	 * The catch-all for stacks that can resume but never got an event. Checks every parked object and wakes what `OnObjectFree` would
	 * (init waiters once the object is initialized and free, one lock waiter per free object), and retries every stack in the polling list.
	 * Called by the VM at the end of its resume phase. It is not budgeted: its cost scales with the number of parked objects, not stacks
	 * @param a_callingFromTasklets Thread mode for the resumed stacks. The VM's `Update` passes false
	 */
	void Update(bool a_callingFromTasklets);

	/**
	 * Removes every parked stack and returns them in a single list, leaving the manager empty. This is only to be used for compatibility
	 * purposes, such as preparing the stacks for the vanilla save logic, or dropping them when the VM's running data is dropped
	 * @return A full list of suspended stacks
	 */
	std::vector<Internal::SuspendedStack> ExtractAllSuspendedStacks();

	/**
	 * The number of stacks currently parked in all lists. Lock-free, so it is cheap enough to check on every function call and return
	 * (nothing else runs when it is zero). Also counted by the VM's freeze check and statistics, which see the manager's stacks as suspended
	 */
	std::uint32_t GetCurrentSuspendedStackCount() const;

private:
	Engine::BSScript::Internal::VirtualMachine*                                       vm;
	std::mutex                                                                        objectStacksLock;     // Guards the lists below. Never held while a stack is resumed, so a resume can re-suspend
	std::unordered_map<BSTSmartPointer<Object>, std::queue<Internal::SuspendedStack>> objectInitStacks;     // Stacks waiting for an object to finish initializing
	std::unordered_map<BSTSmartPointer<Object>, std::queue<Internal::SuspendedStack>> objectWaitingStacks;  // Stacks waiting for another stack to release an object lock
	std::queue<Internal::SuspendedStack>                                              miscellaneousStacks;  // Stacks waiting for non-object reasons (failed retry or out of memory)
#ifdef ENABLE_SKYRIM_VR
	std::queue<Internal::SuspendedStack> waitingPlayroomVRStacks;  // Stacks paused during the VR Playroom
#endif
	std::atomic<uint32_t> totalSuspendedStacks{ 0 };
};
