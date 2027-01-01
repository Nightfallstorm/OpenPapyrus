#pragma once

namespace Engine::Storage
{
	namespace BSScript
	{
		class WritableStringTable;
	}
	struct LoadContext;
	struct SaveContext;
}
namespace Engine::BSScript::Internal
{
	class CodeTasklet;
}
/**
 * Handles pending VM work, both UI and async work
 * UI work is handled in-place as part of the game loop. Asynchronous work is handled
 * through dedicated worker threads
 *
 */
class VMWorkManager
{
public:
	struct EmptyWork
	{};
	struct TaskletWork
	{
		RE::BSTSmartPointer<Engine::BSScript::Internal::CodeTasklet> tasklet;
	};

	using AsyncWork = std::variant<EmptyWork, TaskletWork>;

	explicit VMWorkManager();

	~VMWorkManager();

	/**
	 * Process pending UI work as part of the given game loop. After the pending UI work is processed, any UI work that
	 * gets queued within a short time window will be processed as well, allowing "bursts" of work to be done
	 */
	void ProcessUIWork(float a_budget);

	/**
	 * Queues a work task to be executed on the next UI loop
	 */
	void QueueUIWork(const RE::BSScript::Internal::FunctionMessage& a_message);

	/**
	 * Push a work task to be executed asynchronously
	 *
	 * NOTE: Due to the nature of how async work is executed, the work can start before this method returns!
	 */
	void QueueAsyncWork(const AsyncWork& asyncWork);

	/**
	 * Clears all unprocessed work
	 */
	void ClearAllPendingWork();

	std::uint32_t GetPendingUICount() const;

	/**
	 * Takes every queued UI message out of the queue, in queue order, and leaves it empty
	 */
	std::vector<RE::BSScript::Internal::FunctionMessage> TakeAllUIWork();

	void SaveUIStrings(RE::BSScript::WritableStringTable& a_stringTable);
	bool SaveUIWork(const Engine::Storage::SaveContext& a_context) const;

	bool LoadUIWork(const Engine::Storage::LoadContext& a_context, bool* a_loadOk);

private:
	friend class PendingWorkGuard;

	void PauseWork();
	void ResumeWork();

	// Takes the next queued UI message. False when the queue is empty
	bool TryPopUIWork(RE::BSScript::Internal::FunctionMessage& a_message);

	static void ProcessAsyncWork(const EmptyWork& work);
	static void ProcessAsyncWork(const TaskletWork& work);

	struct SharedWorkerState;

	static void WorkerLoop(const std::shared_ptr<SharedWorkerState>& shared, const std::stop_token& token);

	std::shared_ptr<SharedWorkerState> sharedWorkerState;

	// Fixed after the constructor. The destructor stops them and waits for them for a short while, see there
	std::vector<std::jthread> asyncWorkers;

	// synchronous (UI) work
	mutable std::mutex                                  uiWorkMutex;
	std::queue<RE::BSScript::Internal::FunctionMessage> uiWorkQueue;
	// The size of `uiWorkQueue`, kept current under `uiWorkMutex` and read without it. The UI thread polls it while it waits for messages, and
	// counting the queue never takes the lock
	std::atomic<std::uint32_t> uiWorkCount{ 0 };

	// False while any `PendingWorkGuard` is held. `ProcessUIWork` stops early until the last guard is released
	std::atomic<bool> workActive{ true };
};

/**
 * Helper guard to pause and resume work through RAII guard semantics
 *
 * A pause blocks for at most 200 milliseconds. Any stalled work beyond that will continue normally
 *
 * In general, due to the possibility of stalled work and async workers pausing themselves, it is not a hard guarantee
 * that all work will be parked. However, all work that can park quickly will do so and stay parked until all work guards are releasing,
 * and any caught stalls will be fixed where found and possible. Debug build will explicitly report failure on any stalls caught
 *
 * The UI thread is the usual pauser, from inside a UI message. Async workers can pause as well, from inside their own work. A worker never
 * waits on the UI thread, so neither can leave the other waiting
 *
 * @example PendingWorkGuard workGuard(workManager);
 */
class PendingWorkGuard
{
public:
	explicit PendingWorkGuard(VMWorkManager& a_workManager) : workManager(a_workManager)
	{
		workManager.PauseWork();
	}

	~PendingWorkGuard()
	{
		workManager.ResumeWork();
	}

private:
	VMWorkManager& workManager;
};
