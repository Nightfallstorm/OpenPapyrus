#include "VMWorkManager.h"

#include "OpenVM.h"
#include "engine/BSScript/Internal/CodeTasklet.h"
#include "engine/BSScript/Util.h"
#include "engine/Storage/BSScript/Internal/FunctionMessage.h"
#include "engine/Storage/BSScript/Internal/IFuncCallQuery.h"
#include "engine/Storage/BSScript/WritableStringTable.h"
#include "engine/Storage/Storage.h"

#include <algorithm>

namespace
{
	std::uint32_t GetAsyncWorkerCount()
	{
		// Use half the CPU threads for async work processing, minimum 1
		return std::max(1u, std::thread::hardware_concurrency() / 2);
	}

	thread_local bool isWorkerThread = false;
	// How many nested pauses this worker made from inside its own work. While above 0 it does not count as busy
	thread_local std::uint32_t workerPauseDepth = 0;

	// Long enough for work in progress to finish, short enough to not stall the caller
	constexpr auto kPauseTimeout = std::chrono::milliseconds(200);
}

namespace UIWork
{
	// Not 100% to give some grace for slow natives and type unloading, minimizing frame spikes
	inline constexpr double kRemainingBudgetFraction = 0.95;

	// How long to keep waiting for more messages once the queue ran dry. A worker that got its result back needs to wake up, run its next slice and
	// queue its next call, which takes up to tens of microseconds, so this is well above a wake-up. Every call that arrives inside it is run in the
	// same Update instead of waiting a whole frame
	inline constexpr std::int64_t kMaxIdleMicroseconds = 100;

	// `_mm_pause` count between two looks at the queue, doubling up to the max while nothing arrives
	inline constexpr std::uint32_t kMinPauses = 8;
	inline constexpr std::uint32_t kMaxPauses = 512;
}

struct VMWorkManager::SharedWorkerState
{
	std::mutex                  mutex;  // Guards everything below. Never held while work runs
	std::condition_variable_any workAvailable;
	std::condition_variable     workersIdle;
	std::queue<AsyncWork>       pendingAsyncWork;
	std::uint32_t               pauseCount{ 0 };
	std::uint32_t               busyWorkers{ 0 };
	std::uint32_t               liveWorkers{ 0 };
};

VMWorkManager::VMWorkManager() :
	sharedWorkerState(std::make_shared<SharedWorkerState>())
{
	const auto workerCount = GetAsyncWorkerCount();
	logger::info("Starting {} async workers"sv, workerCount);

	sharedWorkerState->liveWorkers = workerCount;
	asyncWorkers.reserve(workerCount);
	for (std::uint32_t i = 0; i < workerCount; ++i) {
		// The jthread's own stop token, requested by `request_stop` in the destructor
		asyncWorkers.emplace_back([shared = sharedWorkerState](const std::stop_token& a_token) { WorkerLoop(shared, a_token); });
	}
}

VMWorkManager::~VMWorkManager()
{
	// The VM is expected to live until the process ends, so this runs at shutdown only. Ask every worker to stop (the stop token also wakes the
	// parked ones) and give them a moment. A worker stuck in its work is left behind rather than waited for, process death is about to take it
	for (auto& worker : asyncWorkers) {
		worker.request_stop();
	}

	std::uint32_t stranded = 0;
	{
		std::unique_lock lk(sharedWorkerState->mutex);
		if (!sharedWorkerState->workersIdle.wait_for(lk, kPauseTimeout, [&] { return sharedWorkerState->liveWorkers == 0; })) {
			stranded = sharedWorkerState->liveWorkers;
		}
	}

	if (stranded != 0) {
		logger::error("{} async worker(s) were still running their work {} ms after shutdown. Leaving them behind, they stop once their work finishes"sv, stranded, kPauseTimeout.count());
		// A detached thread is not joined by its destructor. It keeps `state` alive until it returns
		for (auto& worker : asyncWorkers) {
			worker.detach();
		}
	}
	// Otherwise every worker returned, and the jthread destructors join them at once
}

void VMWorkManager::ProcessUIWork(float a_budget)
{
	if (!workActive.load(std::memory_order_acquire)) {
		return;  // Paused. The queued work stays where it is until the last guard is released
	}

	if (uiWorkCount.load(std::memory_order_acquire) == 0) {
		return;  // Nothing queued, so there is nothing to wait for either. The wait below only follows work that was already running
	}

	using Clock = std::chrono::steady_clock;
	const auto startTime = Clock::now();
	const auto deadline = startTime + std::chrono::microseconds(static_cast<std::int64_t>(a_budget * 1000.0f * UIWork::kRemainingBudgetFraction));

	auto          lastServed = startTime;
	std::uint32_t pauses = UIWork::kMinPauses;

	RE::BSScript::Internal::FunctionMessage message;
	// A message can pause the work itself (through a native), so this is checked for every message
	while (workActive.load(std::memory_order_acquire) && Clock::now() < deadline) {
		if (TryPopUIWork(message)) {
			switch (message.type) {
			case RE::BSScript::Internal::FunctionMessage::Type::kCall:
				{
					Engine::BSScript::Internal::OpenVM::GetSingleton()->AttemptFunctionCall(message.stack, message.funcQuery, false);
					break;
				}
			case RE::BSScript::Internal::FunctionMessage::Type::kReturn:
				{
					Engine::BSScript::Internal::OpenVM::GetSingleton()->AttemptFunctionReturn(message.stack, true, false);
					break;
				}
			default:
				{
					Engine::BSScript::FormatAndPostErrorNoStack(Engine::BSScript::Internal::OpenVM::GetSingleton()->GetErrorLogger(), Engine::BSScript::Internal::Severity::kError, "Internal Error: Unknown function message");
				}
			}

			lastServed = Clock::now();
			pauses = UIWork::kMinPauses;
			continue;
		}

		// Nothing queued. Workers are still running script code that is about to call a native, so wait a little before giving the frame back
		if (std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - lastServed).count() >= UIWork::kMaxIdleMicroseconds) {
			break;
		}

		// Back off while waiting for the next message. A worker only needs microseconds to queue it
		for (std::uint32_t i = 0; i < pauses; ++i) {
			if (uiWorkCount.load(std::memory_order_relaxed) != 0) {
				break;
			}
			_mm_pause();
		}
		if (pauses < UIWork::kMaxPauses) {
			pauses *= 2;
		} else {
			std::this_thread::yield();
		}
	}
}

bool VMWorkManager::TryPopUIWork(RE::BSScript::Internal::FunctionMessage& a_message)
{
	if (uiWorkCount.load(std::memory_order_acquire) == 0) {
		return false;  // Cheap look first, so waiting for messages does not take the lock
	}

	std::lock_guard guard(uiWorkMutex);
	if (uiWorkQueue.empty()) {
		return false;
	}
	a_message = uiWorkQueue.front();
	uiWorkQueue.pop();
	uiWorkCount.store(static_cast<std::uint32_t>(uiWorkQueue.size()), std::memory_order_release);
	return true;
}

void VMWorkManager::QueueUIWork(const RE::BSScript::Internal::FunctionMessage& a_message)
{
	std::lock_guard guard(uiWorkMutex);
	uiWorkQueue.push(a_message);
	uiWorkCount.store(static_cast<std::uint32_t>(uiWorkQueue.size()), std::memory_order_release);
}

void VMWorkManager::QueueAsyncWork(const AsyncWork& asyncWork)
{
	{
		std::lock_guard lk(sharedWorkerState->mutex);
		sharedWorkerState->pendingAsyncWork.push(asyncWork);
	}
	sharedWorkerState->workAvailable.notify_one();
}

void VMWorkManager::ClearAllPendingWork()
{
	std::queue<AsyncWork>                               discardedAsyncWork;
	std::queue<RE::BSScript::Internal::FunctionMessage> discardedUIWork;
	{
		std::lock_guard guard(sharedWorkerState->mutex);
		std::lock_guard guard2(uiWorkMutex);
		discardedAsyncWork.swap(sharedWorkerState->pendingAsyncWork);
		discardedUIWork.swap(uiWorkQueue);
		uiWorkCount.store(0, std::memory_order_release);
	}
}

std::uint32_t VMWorkManager::GetPendingUICount() const
{
	return uiWorkCount.load(std::memory_order_acquire);
}

std::vector<Internal::FunctionMessage> VMWorkManager::TakeAllUIWork()
{
	std::vector<Internal::FunctionMessage> messages;

	std::lock_guard guard(uiWorkMutex);
	messages.reserve(uiWorkQueue.size());
	while (!uiWorkQueue.empty()) {
		messages.push_back(std::move(uiWorkQueue.front()));
		uiWorkQueue.pop();
	}
	uiWorkCount.store(0, std::memory_order_release);
	return messages;
}

void VMWorkManager::SaveUIStrings(WritableStringTable& a_stringTable)
{
	std::lock_guard guard(uiWorkMutex);
	// Deliberate copy!
	auto copiedQueue = uiWorkQueue;

	while (!copiedQueue.empty()) {
		auto message = copiedQueue.front();
		copiedQueue.pop();
		if (message.funcQuery) {
			Engine::Storage::As<Engine::Storage::BSScript::Internal::IFuncCallQuery>(*message.funcQuery).RegisterStrings(a_stringTable);
		}
	}
}

bool VMWorkManager::SaveUIWork(const Engine::Storage::SaveContext& a_context) const
{
	std::lock_guard guard(uiWorkMutex);
	if (a_context.storage->WriteValue<std::uint32_t>(static_cast<std::uint32_t>(uiWorkQueue.size())) != BSStorageDefs::ErrorCode::kSuccess) {
		return false;  // No message, like the original
	}

	// Deliberate copy!
	auto copiedQueue = uiWorkQueue;

	bool ok = true;
	while (ok && !copiedQueue.empty()) {
		auto message = copiedQueue.front();
		copiedQueue.pop();
		ok = Engine::Storage::As<Engine::Storage::BSScript::Internal::FunctionMessage>(message).Write(a_context);
		if (!ok) {
			break;
		}
	}

	if (!ok) {
		Engine::BSScript::Internal::OpenVM::GetSingleton()->FormatAndPostMessage("Failed to write function call/return message to save game", Engine::BSScript::Internal::Severity::kError);
	}
	return ok;
}

bool VMWorkManager::LoadUIWork(const Engine::Storage::LoadContext& a_context, bool* a_loadOk)
{
	std::lock_guard guard(uiWorkMutex);
	using ErrorCode = BSStorageDefs::ErrorCode;

	std::uint32_t count = 0;
	bool          ok = a_context.storage->ReadValue(count) == ErrorCode::kSuccess;  // Stays 0 when the read fails

	Engine::Storage::BSScript::Internal::FunctionMessage message{};  // One for the whole loop, as in the original: the read overwrites it
	for (std::uint32_t i = 0; i < count && ok; ++i) {
		bool messageOk = true;
		ok = Engine::Storage::As<Engine::Storage::BSScript::Internal::FunctionMessage>(message).Read(a_context, &messageOk);

		if (!ok || !messageOk) {
			Engine::BSScript::Internal::OpenVM::GetSingleton()->FormatAndPostMessage("Failed to read function call/return message from save game", Engine::BSScript::Internal::Severity::kError);
			*a_loadOk = false;
		} else {
			uiWorkQueue.push(message);
			uiWorkCount.store(static_cast<std::uint32_t>(uiWorkQueue.size()), std::memory_order_release);
		}
	}
	return ok;
}

void VMWorkManager::PauseWork()
{
#ifndef NDEBUG
	if (isWorkerThread) {
		logger::debug("Async worker {} requested a pause from inside its work. This is discouraged. Its own work keeps running, the other workers park once theirs finishes", GetCurrentThreadId());
	}
#endif

	std::unique_lock lk(sharedWorkerState->mutex);

	// From here no worker starts new work: the check happens under this same lock
	++sharedWorkerState->pauseCount;

	// The UI thread stops its work from here until the resume. A worker never waits on the UI thread, so this wait only depends on workers
	// finishing the slice they are running, whoever pauses
	workActive.store(false, std::memory_order_release);

	// A worker pausing from inside its work is running that work, so it stops counting as busy until it resumes. That is what keeps it from
	// waiting for itself, and keeps several workers pausing at once from waiting for each other
	if (isWorkerThread && workerPauseDepth++ == 0) {
		--sharedWorkerState->busyWorkers;
		sharedWorkerState->workersIdle.notify_all();
	}

	if (!sharedWorkerState->workersIdle.wait_for(lk, kPauseTimeout, [&] { return sharedWorkerState->busyWorkers == 0; })) {
		const auto message = std::format("{} async worker(s) did not stop within {} ms of a pause (requested from {}). Continuing anyway: they park as soon as the work they are running finishes",
			sharedWorkerState->busyWorkers, kPauseTimeout.count(), isWorkerThread ? "an async worker" : "a thread that is not an async worker");
		logger::error("{}", message);

#ifndef NDEBUG
		// Debug builds are strict: a work stall is a bug to fix where it happens. Release builds keep the log above and carry on
		SKSE::stl::report_and_fail(message);
#endif
	}
}

void VMWorkManager::ResumeWork()
{
#ifndef NDEBUG
	if (isWorkerThread) {
		logger::debug("Async worker {} resumed the work it paused", GetCurrentThreadId());
	}
#endif

	bool resumed;
	{
		std::lock_guard lk(sharedWorkerState->mutex);
		assert(sharedWorkerState->pauseCount > 0);
		--sharedWorkerState->pauseCount;
		resumed = sharedWorkerState->pauseCount == 0;
		if (resumed) {
			workActive.store(true, std::memory_order_release);
		}

		// The worker is running its work again, with no pause of its own left
		if (isWorkerThread && --workerPauseDepth == 0) {
			++sharedWorkerState->busyWorkers;
		}
	}

	if (resumed) {
		sharedWorkerState->workAvailable.notify_all();
	}
}

void VMWorkManager::ProcessAsyncWork([[maybe_unused]] const EmptyWork& work)
{
	// No-op. Kept for cases where no work was found
}

void VMWorkManager::ProcessAsyncWork(const TaskletWork& work)
{
	work.tasklet->Process();
}

void VMWorkManager::WorkerLoop(const std::shared_ptr<SharedWorkerState>& a_state, const std::stop_token& a_token)
{
	isWorkerThread = true;
	// Keep low priority. Other skyrim logic should always take precedent over this
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

	auto&            shared = *a_state;
	std::unique_lock lk(shared.mutex);
	while (true) {
		// Wakes on a push, on the last resume and on stop. While paused nothing is taken, so a worker that was stalled through a pause parks right here
		shared.workAvailable.wait(lk, a_token, [&] { return shared.pauseCount == 0 && !shared.pendingAsyncWork.empty(); });
		if (a_token.stop_requested()) {
			break;
		}

		{
			auto work = std::move(shared.pendingAsyncWork.front());
			shared.pendingAsyncWork.pop();
			++shared.busyWorkers;
			lk.unlock();

			try {
				std::visit([](const auto& w) { ProcessAsyncWork(w); }, work);
			} catch (...) {
				// Should never happen
				SKSE::stl::report_and_fail("Async worker threw an exception while processing");
			}
		}  // The work, and the last reference to its tasklet, is released here, outside the lock

		lk.lock();
		--shared.busyWorkers;
		shared.workersIdle.notify_all();
	}

	logger::debug("Worker {} stopped", GetCurrentThreadId());
	--shared.liveWorkers;
	shared.workersIdle.notify_all();
}
