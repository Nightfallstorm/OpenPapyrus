#pragma once
#include "PCH.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace Engine::BSScript::Internal
{
	class CodeTasklet;
}

// DIVERGENCE: Tasklet decoupling. Vanilla runs tasklets inside the per-frame VM job; this manages all tasklet work
// separately from the VM, on low-priority worker threads. This allows tasklets to run fully independent of framerate,
// shifting the bottleneck of script execution to the CPU's capabilities, not FPS

class TaskletManager
{
public:
	explicit TaskletManager();

	~TaskletManager();

	TaskletManager(const TaskletManager&) = delete;
	TaskletManager(TaskletManager&&) = delete;
	TaskletManager& operator=(const TaskletManager&) = delete;
	TaskletManager& operator=(TaskletManager&&) = delete;

	/**
	 * Pushes a task for queued execution
	 * @param tasklet Tasklet to push
	 */
	void PushTask(Engine::BSScript::Internal::CodeTasklet* tasklet);

	/**
	 * Discards every queued task. Halts execution while doing so (nests with other Stop/Start holds)
	 */
	void ClearAllTasks();

	/**
	 * Releases one hold taken by StopExecution. Workers resume once every hold is released.
	 * An unbalanced call is ignored
	 */
	void StartExecution();

	/**
	 * Takes a hold that stops execution. Blocks until every running task has finished.
	 * Holds nest, so every StopExecution needs a matching StartExecution (prefer TaskletExecutionGuard)
	 */
	void StopExecution();

private:
	void WorkerLoop();

	std::mutex                                           lock;
	std::condition_variable                              workAvailable;  // Workers wait here for (runnable && queue not empty) or quit
	std::condition_variable                              workersIdle;    // StopExecution waits here for running tasks to finish
	std::deque<Engine::BSScript::Internal::CodeTasklet*> taskQueue;
	std::size_t                                          running_{ 0 };      // Tasks currently inside Process
	std::size_t                                          stopWaiters_{ 0 };  // Threads waiting in StopExecution
	std::uint32_t                                        stopDepth_{ 0 };    // Workers only pick up tasks while this is 0
	bool                                                 quit_{ false };
	std::vector<std::thread>                             workers_;
};

// Helper guard, guarantees no tasklet execution during the scoped block. Blocks until tasklet execution halts
class TaskletExecutionGuard final
{
public:
	TaskletExecutionGuard() = delete;
	explicit TaskletExecutionGuard(TaskletManager& a_manager) : tasklet_manager(a_manager)
	{
		tasklet_manager.StopExecution();
	}

	~TaskletExecutionGuard()
	{
		tasklet_manager.StartExecution();
	}

	TaskletExecutionGuard(const TaskletExecutionGuard&) = delete;
	TaskletExecutionGuard(TaskletExecutionGuard&&) = delete;
	TaskletExecutionGuard& operator=(const TaskletExecutionGuard&) = delete;
	TaskletExecutionGuard& operator=(TaskletExecutionGuard&&) = delete;

private:
	TaskletManager& tasklet_manager;  // 0
};
