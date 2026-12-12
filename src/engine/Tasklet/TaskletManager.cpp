#include "TaskletManager.h"

#include "Version.h"
#include "engine/BSScript/Internal/CodeTasklet.h"

#include <windows.h>

namespace
{
	constexpr auto MAX_WORKERS = 6;

	std::uint32_t GetWorkerCount()
	{
		if (const auto maxForCPU = std::thread::hardware_concurrency() / 2; maxForCPU < MAX_WORKERS) {
			// CPU is core limited, only use half its threads for tasklet processing, minimum 1
			return std::max(1u, maxForCPU);
		}
		
		// Beefier CPU, capped to the maximum
		return MAX_WORKERS;
	}

	// Set on the pool's own threads, so StopExecution knows not to wait for the task that is calling it
	thread_local bool isWorkerThread = false;
}

TaskletManager::TaskletManager()
{
	const auto workerCount = GetWorkerCount();
	logger::info("Starting up tasklet management with {} workers"sv, workerCount);

	workers_.reserve(workerCount);
	for (std::uint32_t i = 0; i < workerCount; ++i) {
		workers_.emplace_back([this] { WorkerLoop(); });
	}
}

TaskletManager::~TaskletManager()
{
	logger::info("Stopping tasklet management with {} workers"sv, workers_.size());

	{
		std::lock_guard lk(lock);
		quit_ = true;
	}
	workAvailable.notify_all();

	for (auto& worker : workers_) {
		worker.join();
	}
}

void TaskletManager::WorkerLoop()
{
	isWorkerThread = true;
	// Keep low priority. Other skyrim logic should always take precedent over this
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

	std::unique_lock lk(lock);
	while (true) {
		workAvailable.wait(lk, [&] { return quit_ || (stopDepth_ == 0 && !taskQueue.empty()); });
		if (quit_)
			return;

		const auto tasklet = taskQueue.front();
		taskQueue.pop_front();
		++running_;  // Counted under the same lock that pops, so StopExecution never sees a task that is neither queued nor running
		lk.unlock();

		try {
			tasklet->Process();
		} catch (...) {
			// Should never happen
			SKSE::stl::report_and_fail("CodeTasklet threw an exception while processing");
		}

		lk.lock();
		--running_;
		// A task calling StopExecution on a worker leaves itself running, so waiters are satisfied at <= 1 there
		if (stopWaiters_ != 0 && running_ <= 1)
			workersIdle.notify_all();
	}
}

void TaskletManager::PushTask(Engine::BSScript::Internal::CodeTasklet* tasklet)
{
	{
		std::lock_guard lk(lock);
		taskQueue.push_back(tasklet);
	}
	workAvailable.notify_one();
}

void TaskletManager::ClearAllTasks()
{
	// Without the hold, a running task could push itself back right after the clear
	TaskletExecutionGuard guard(*this);
	{
		std::lock_guard lk(lock);
		taskQueue.clear();
	}
}

void TaskletManager::StartExecution()
{
	{
		std::lock_guard lk(lock);
		if (stopDepth_ != 0)
			--stopDepth_;

		if (stopDepth_ != 0)
			return;  // Another hold is still active
	}
	// Re-notify in case queued work is available
	workAvailable.notify_all();
}

void TaskletManager::StopExecution()
{
	// Upper bound for the wait. The VM is frozen (no tasklet mid-batch) before anything stops execution, so a task still running after this is stuck
	constexpr auto kTimeout = std::chrono::seconds(5);

	// A task that stops execution from a worker can never wait for itself to finish
	const std::size_t ownRunning = isWorkerThread ? 1 : 0;
	if (isWorkerThread)
		logger::warn("StopExecution called from a tasklet worker, not waiting for the calling task"sv);

	std::unique_lock lk(lock);
	++stopDepth_;  // Workers stop picking up new tasks
	++stopWaiters_;
	const bool idled = workersIdle.wait_for(lk, kTimeout, [&] { return running_ <= ownRunning; });
	--stopWaiters_;

	if (idled) {
		return;
	}

	// Never expected. A tasklet that does not finish its batch is stuck, which means a native that does not return, most likely one waiting on a lock the caller holds.
	const std::string report = std::format("[{}] A tasklet did not finish within {} ms while the VM was stopped ({} still running, stop depth {}). The VM is stuck inside a hung native function", Project::Version::NAME,
		std::chrono::duration_cast<std::chrono::milliseconds>(kTimeout).count(), running_ - ownRunning, stopDepth_);

	SKSE::stl::report_and_fail(report);
}
